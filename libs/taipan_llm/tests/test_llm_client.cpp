// SPDX-License-Identifier: MIT
// libs/taipan_llm/tests/test_llm_client.cpp — Wave 4.1 unit + integration tests.
//
// Covers (ROADMAP Wave 4.1, INTENTS.md §2.2):
//   * HarnessConfig parsing (worker + architect + per-profile/global proxy +
//     HTTPS_PROXY/HTTP_PROXY/ALL_PROXY overlay + required `worker` enforcement
//     + absent `architect` => nullopt + round-trip through the hand-rolled
//     serializer);
//   * SseParser gluing of `data:` payloads torn across 1–3 byte chunks, with
//     content / reasoning_content / several parallel tool_calls, terminal
//     [DONE], the Fail-Fast malformed_json sweep (unbalanced brackets after
//     end_stream) and the happy-path complete JSON arguments;
//   * live integration against `taipan::http1::Http1Server` on port 0 (a
//     middleware shim returns the raw OpenAI/GigaChat-shaped SSE body — no DTO
//     reflection in this TU), direct dial, transparent HTTP proxy mode and
//     the Fail-Fast tripwire over the wire, plus token callback counts;
//   * a raw CONNECT tunnel handshake (the https-through-http-proxy path) and
//     the typed SOCKS5 out-of-scope error.
//
// The SSE parser and provider config are deliberately reflection-free
// (AGENTS.md §4), so this TU does NOT need -freflection; taipan::codec
// propagates the flag anyway through target_link_libraries and the non-rung
// code compiles either way.

#include "taipan/llm/llm_client.hpp"
#include "taipan/llm/provider_config.hpp"
#include "taipan/llm/sse_stream_parser.hpp"
#include "taipan/http1/server.hpp"
#include "taipan/web/ports.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

using namespace taipan::llm;
using namespace std::chrono_literals;

namespace web = taipan::core;

// --- fixtures: raw POSIX socket helpers (this TU is the adapter test layer) --
// Same vocabulary as libs/taipan_mcp's epoll tests: Fd RAII, dial, send_all.
// OS headers are confined to this test TU.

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

  private:
    int fd_{-1};
};

static auto dial(std::uint16_t port) -> Fd
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("dial: socket() failed");
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = ::htons(port);
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("dial: connect() failed");
    }
    return Fd{fd};
}

static void send_all(int fd, std::string_view data) noexcept
{
    while (!data.empty()) {
        const auto r = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (r < 0) { if (errno == EINTR) continue; return; }
        data.remove_prefix(static_cast<std::size_t>(r));
    }
}

// --- mock SSE body builders ---------------------------------------------------

[[nodiscard]] static auto openai_sse(const std::vector<std::string>& data_payloads) -> std::string
{
    std::string body;
    for (const auto& p : data_payloads) {
        body += "data: ";
        body += p;
        body += "\n";
    }
    body += "data: [DONE]\n";
    return body;
}

[[nodiscard]] static auto sse_chunked(const std::string& body, int chunk_bytes) -> std::vector<std::string>
{
    // Tear the wire body into chunk_bytes-sized fragments (1..3) to exercise
    // the line-buffer glue exactly as a real TCP stream would deliver it.
    std::vector<std::string> out;
    for (std::size_t i = 0; i < body.size(); i += static_cast<std::size_t>(chunk_bytes)) {
        const auto n = std::min(static_cast<std::size_t>(chunk_bytes), body.size() - i);
        out.emplace_back(body.substr(i, n));
    }
    return out;
}

// --- live mock: taipan::http1::Http1Server on port 0 --------------------------
// The router carries ONE middleware that short-circuits POST /v1/chat/completions
// with a raw SSE body (text/event-stream). No DTO reflection in this TU.
//
// LIFETIME RULE: Http1Server holds a reference to the Router, so the Router
// MUST outlive the accept thread — both live together in the returned
// MockServer fixture (a unique_ptr-only helper died here: stack-use-after-
// return inside Router::dispatch, caught by ASan).

struct MockServer {
    web::Router router;
    std::unique_ptr<taipan::http1::Http1Server> server;
    std::uint16_t port{0};
};

static auto make_mock_server(const std::string& sse_body, const std::string& content_type = "text/event-stream") -> MockServer
{
    static std::string g_sse;           // stable storage for the middleware closure
    g_sse = sse_body;
    MockServer ms;
    ms.router.use([content_type](web::RequestHead& head, web::ByteStream&, web::AbortSignal&, web::Router::NextFn& next)
                  -> web::RawResponse {
        if (head.method == web::HttpMethod::Post && head.path == "/v1/chat/completions") {
            return web::RawResponse{200, {{"Content-Type", content_type}}, g_sse};
        }
        return next();
    });
    ms.server = std::make_unique<taipan::http1::Http1Server>(ms.router);
    ms.server->start(0);
    ms.port = ms.server->bound_port();
    return ms;
}

// --- 1. HarnessConfig parsing + env overlay (worker/architect/proxy) ---------

TEST(Config, WorkerArchitectProxyRoundTrip)
{
    const std::string doc = R"json({
        "worker": {"name":"worker","base_url":"https://api.gigachat.ru","api_key_env":"GIGACHAT_TOKEN","model":"GigaChat-Pro","proxy_url":"","timeout_ms":20000,"temperature":0.3,"max_tokens":2048},
        "architect": {"name":"architect","base_url":"http://127.0.0.1:8080","api_key_env":"ARCH_KEY","model":"arch-1","proxy_url":"socks5h://127.0.0.1:1080","timeout_ms":60000,"temperature":1.0,"max_tokens":8192},
        "proxy_url": "http://proxy.local:3128"
    })json";
    auto r = parse_harness_config(doc);
    ASSERT_TRUE(r) << config_error_name(r.error().kind);
    const auto& c = *r;
    EXPECT_EQ(c.worker.name, "worker");
    EXPECT_EQ(c.worker.base_url, "https://api.gigachat.ru");
    EXPECT_EQ(c.worker.api_key_env, "GIGACHAT_TOKEN");
    EXPECT_EQ(c.worker.model, "GigaChat-Pro");
    EXPECT_EQ(c.worker.timeout_ms, 20000);
    EXPECT_DOUBLE_EQ(c.worker.temperature, 0.3);
    EXPECT_EQ(c.worker.max_tokens, 2048);
    ASSERT_TRUE(c.architect.has_value());
    EXPECT_EQ(c.architect->proxy_url, "socks5h://127.0.0.1:1080");
    EXPECT_EQ(effective_proxy_url(c, c.worker), "http://proxy.local:3128");  // global wins
    EXPECT_EQ(effective_proxy_url(c, *c.architect), "socks5h://127.0.0.1:1080"); // per-profile wins
    const auto round = harness_config_to_json(c);
    auto r2 = parse_harness_config(round);
    ASSERT_TRUE(r2);
    EXPECT_EQ(r2->worker.model, "GigaChat-Pro");
    EXPECT_EQ(r2->architect->max_tokens, 8192);
    EXPECT_EQ(r2->proxy_url.value_or(""), "http://proxy.local:3128");
}

TEST(Config, EnvProxyOverlayAndMissingWorker)
{
    HarnessConfig c{};
    c.worker.name = "w"; c.worker.base_url = "http://h:1"; c.worker.api_key_env = "K";
    c.worker.model = "m"; c.worker.timeout_ms = 1; c.worker.temperature = 0; c.worker.max_tokens = 1;
    ASSERT_EQ(effective_proxy_url(c, c.worker), "");  // nothing configured
    ::setenv("ALL_PROXY", "http://all:1080", 1);
    EXPECT_EQ(effective_proxy_url(c, c.worker), "http://all:1080");
    ::setenv("HTTP_PROXY", "http://http:3128", 1);
    EXPECT_EQ(effective_proxy_url(c, c.worker), "http://http:3128");
    ::setenv("HTTPS_PROXY", "http://https:8080", 1);
    EXPECT_EQ(effective_proxy_url(c, c.worker), "http://https:8080");
    ::unsetenv("HTTPS_PROXY"); ::unsetenv("HTTP_PROXY"); ::unsetenv("ALL_PROXY");

    auto noarch = parse_harness_config(R"json({"worker":{"name":"w","base_url":"x","api_key_env":"k","model":"m","proxy_url":"","timeout_ms":1,"temperature":0,"max_tokens":1}})json");
    ASSERT_TRUE(noarch) << config_error_name(noarch.error().kind);
    EXPECT_FALSE(noarch->architect.has_value());
    EXPECT_FALSE(noarch->proxy_url.has_value());

    auto noworker = parse_harness_config(R"json({"architect":{"name":"a","base_url":"x","api_key_env":"k","model":"m","proxy_url":"","timeout_ms":1,"temperature":0,"max_tokens":1}})json");
    ASSERT_FALSE(noworker);
    EXPECT_EQ(noworker.error().kind, ConfigErrorKind::MissingRequiredField);

    auto no_worker_key = parse_harness_config(R"json({"x":1})json");
    ASSERT_FALSE(no_worker_key);
    EXPECT_EQ(no_worker_key.error().kind, ConfigErrorKind::MissingRequiredField);

    // Tolerant scanner: a value that is not an object is still a hard error
    // (MalformedJson from the nested profile parse) — never an Ok.
    auto bad_value = parse_harness_config(R"json({"worker": 5})json");
    EXPECT_FALSE(bad_value);
    auto truncated = parse_harness_config(R"json({"worker": )json");
    EXPECT_FALSE(truncated);   // incomplete document must never parse as Ok
}

// --- 2. SseParser: torn 1–3 byte chunks, parallel tool_calls, Fail-Fast ------

TEST(SseParser, TornChunksContentAndReasoning)
{
    // content + reasoning_content deltas torn at 1..3 byte boundaries.
    const std::string body = openai_sse({
        R"json({"choices":[{"delta":{"content":"Hel"}}])json",
        R"json({"choices":[{"delta":{"content":"lo, "}}])json",
        R"json({"choices":[{"delta":{"reasoning_content":"think"}}])json",
        R"json({"choices":[{"delta":{"reasoning_content":"ing"}}])json",
    });
    SseParser p;
    int tokens = 0;
    int finished = 0;
    SseTokenCallback cb = [&](std::string_view delta, bool fin) {
        if (!delta.empty()) ++tokens;
        if (fin) ++finished;
    };
    for (const auto& chunk : sse_chunked(body, 2)) p.feed(chunk, &cb);
    p.end_stream(&cb);
    EXPECT_TRUE(p.saw_done());
    EXPECT_TRUE(p.message().stream_finished);
    EXPECT_EQ(p.message().content, "Hello, ");
    EXPECT_EQ(p.message().reasoning_content, "thinking");
    EXPECT_EQ(tokens, 4);                 // four data payloads; [DONE] is NOT a token
    EXPECT_EQ(finished, 1);               // terminal callback exactly once
}

TEST(SseParser, ParallelToolCallsAndFailFastSweep)
{
    // Two parallel tool calls (index 0 and 1) with id/name/arguments fragments
    // spread across deltas; call 1 ends with deliberately UNBALANCED JSON so
    // end_stream() must flag malformed_json (Fail-Fast, Wave 4.1 §3).
    const std::string body = openai_sse({
        R"json({"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_019","function":{"name":"read_","arguments":"{\"p"}}]}}]})json",
        R"json({"choices":[{"delta":{"tool_calls":[{"index":1,"id":"call_020","function":{"name":"write_","arguments":"{"}}]}}]})json",
        R"json({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"name":"file","arguments":"ath\":\"/tmp/x\"}"}}]}}])json",
        R"json({"choices":[{"delta":{"tool_calls":[{"index":1,"function":{"arguments":"\"a\":1"}}]}}]})json",  // unbalanced: no closing brace
    });
    SseParser p;
    int finished = 0;
    SseTokenCallback cb = [&](std::string_view delta, bool fin) {
        if (fin) { ++finished; EXPECT_TRUE(p.saw_done()); }
        (void)delta;
    };
    for (const auto& chunk : sse_chunked(body, 3)) p.feed(chunk, &cb);
    p.end_stream(&cb);
    const auto& msg = p.message();
    ASSERT_EQ(msg.tool_calls.size(), 2u);
    EXPECT_EQ(msg.tool_calls[0].id, "call_019");
    EXPECT_EQ(msg.tool_calls[0].name, "read_file");
    EXPECT_EQ(msg.tool_calls[0].arguments_json, R"json({"path":"/tmp/x"})json");
    EXPECT_FALSE(msg.tool_calls[0].malformed_json) << "balanced JSON must NOT be flagged";
    EXPECT_EQ(msg.tool_calls[1].id, "call_020");
    EXPECT_EQ(msg.tool_calls[1].name, "write_");
    EXPECT_TRUE(msg.tool_calls[1].malformed_json) << "unbalanced arguments must trip Fail-Fast";
    EXPECT_TRUE(msg.saw_error);
    EXPECT_EQ(finished, 1);
}

TEST(SseParser, EmptyArgumentsAreLegalAndResetBetweenStreams)
{
    SseParser p;
    p.feed("data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"name\":\"t\",\"arguments\":\"\"}}]}}]}\n", nullptr);
    p.end_stream(nullptr);
    EXPECT_FALSE(p.message().tool_calls.empty());
    EXPECT_EQ(p.message().tool_calls[0].arguments_json, "");
    EXPECT_FALSE(p.message().tool_calls[0].malformed_json);   // empty => legal
    EXPECT_FALSE(p.message().stream_finished);               // no [DONE] line
    p.reset();
    EXPECT_FALSE(p.saw_done());
    EXPECT_TRUE(p.message().tool_calls.empty());
}

// Raw one-shot TCP mock that captures the request body verbatim (used by the
// OpenAI tools / tool_choice / tool_call_id assertions below): accepts ONE
// connection, drains the request headers, reads exactly Content-Length body
// bytes into `captured_body`, replies the fixed SSE body and closes. The
// worker thread is returned to the caller for an explicit join (ASan-clean:
// no detached threads, no fd leaks).

struct RawCapture {
    std::uint16_t port{0};
    std::thread worker;
};

[[nodiscard]] static auto make_raw_capture_server(const std::string& sse, std::string& captured_body) -> RawCapture
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) throw std::runtime_error("raw capture mock: socket() failed");
    const int on = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(listen_fd);
        throw std::runtime_error("raw capture mock: bind() failed");
    }
    socklen_t addr_len = sizeof(addr);
    ::getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len);
    const std::uint16_t port = ::ntohs(addr.sin_port);
    if (::listen(listen_fd, 4) < 0) {
        ::close(listen_fd);
        throw std::runtime_error("raw capture mock: listen() failed");
    }

    RawCapture rc;
    rc.port = port;
    rc.worker = std::thread{[listen_fd, &sse, &captured_body] {
        struct ListenGuard { int fd; ~ListenGuard() noexcept { ::close(fd); } } lg{listen_fd};
        struct sockaddr_in c {};
        socklen_t clen = sizeof(c);
        const int cfd = ::accept4(listen_fd, reinterpret_cast<struct sockaddr*>(&c), &clen, SOCK_CLOEXEC);
        if (cfd < 0) return;
        struct ConnGuard { int fd; ~ConnGuard() noexcept { ::close(fd); } } cg{cfd};
        char buf[4096];
        std::string req;
        struct timeval tv {};
        tv.tv_sec = 2; tv.tv_usec = 0;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        for (;;) {
            const int n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<std::size_t>(n));
            if (req.find("\r\n\r\n") != std::string::npos) break;
        }
        const auto head_end = req.find("\r\n\r\n");
        if (head_end != std::string::npos) {
            std::string_view headers{req};
            headers = headers.substr(0, head_end);
            std::size_t cl = 0;
            for (std::size_t i = 0; i + 14 <= headers.size(); ) {
                const auto nl = headers.find("\r\n", i);
                const auto line = headers.substr(i, nl - i);
                if (line.starts_with("Content-Length:") || line.starts_with("content-length:")) {
                    auto digits = line.substr(15);
                    while (!digits.empty() && (digits.front() == ' ' || digits.front() == '\t')) digits.remove_prefix(1);
                    std::from_chars(digits.data(), digits.data() + digits.size(), cl);
                    break;
                }
                if (nl == std::string_view::npos) break;
                i = nl + 2;
            }
            const std::size_t body_start = head_end + 4;
            while (req.size() - body_start < cl) {
                const int n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<std::size_t>(n));
            }
            if (body_start + cl <= req.size()) captured_body = req.substr(body_start, cl);
        }
        std::string head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
                           "Connection: close\r\nContent-Length: " + std::to_string(sse.size()) + "\r\n\r\n";
        const std::string resp = head + sse;
        for (int sent = 0; sent < static_cast<int>(resp.size()); ) {
            const int r = ::send(cfd, resp.data() + sent, static_cast<int>(resp.size()) - sent, MSG_NOSIGNAL);
            if (r <= 0) break;
            sent += r;
        }
    }};
    return rc;
}

// Raw one-shot TCP mock that captures the request HEADERS verbatim (not just
// the body) and replies a caller-chosen body with a caller-chosen Content-Type
// (defaults to the plain JSON Chat Completion shape used by stream:false).
[[nodiscard]] static auto make_raw_capture_server_json(const std::string& reply_body, std::string& captured_body,
                                                       std::string& captured_head, const std::string& content_type = "application/json") -> RawCapture
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) throw std::runtime_error("raw json mock: socket() failed");
    const int on = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(listen_fd);
        throw std::runtime_error("raw json mock: bind() failed");
    }
    socklen_t addr_len = sizeof(addr);
    ::getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len);
    const std::uint16_t port = ::ntohs(addr.sin_port);
    if (::listen(listen_fd, 4) < 0) {
        ::close(listen_fd);
        throw std::runtime_error("raw json mock: listen() failed");
    }

    RawCapture rc;
    rc.port = port;
    rc.worker = std::thread{[listen_fd, &reply_body, &captured_body, &captured_head, content_type] {
        struct ListenGuard { int fd; ~ListenGuard() noexcept { ::close(fd); } } lg{listen_fd};
        struct sockaddr_in c {};
        socklen_t clen = sizeof(c);
        const int cfd = ::accept4(listen_fd, reinterpret_cast<struct sockaddr*>(&c), &clen, SOCK_CLOEXEC);
        if (cfd < 0) return;
        struct ConnGuard { int fd; ~ConnGuard() noexcept { ::close(fd); } } cg{cfd};
        char buf[4096];
        std::string req;
        struct timeval tv {};
        tv.tv_sec = 2; tv.tv_usec = 0;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        for (;;) {
            const int n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<std::size_t>(n));
            if (req.find("\r\n\r\n") != std::string::npos) break;
        }
        const auto head_end = req.find("\r\n\r\n");
        if (head_end != std::string::npos) {
            captured_head = req.substr(0, head_end);
            std::string_view headers{req};
            headers = headers.substr(0, head_end);
            std::size_t cl = 0;
            for (std::size_t i = 0; i + 14 <= headers.size(); ) {
                const auto nl = headers.find("\r\n", i);
                const auto line = headers.substr(i, nl - i);
                if (line.starts_with("Content-Length:") || line.starts_with("content-length:")) {
                    auto digits = line.substr(15);
                    while (!digits.empty() && (digits.front() == ' ' || digits.front() == '\t')) digits.remove_prefix(1);
                    std::from_chars(digits.data(), digits.data() + digits.size(), cl);
                    break;
                }
                if (nl == std::string_view::npos) break;
                i = nl + 2;
            }
            const std::size_t body_start = head_end + 4;
            while (req.size() - body_start < cl) {
                const int n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<std::size_t>(n));
            }
            if (body_start + cl <= req.size()) captured_body = req.substr(body_start, cl);
        }
        const std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: " + content_type +
                                 "\r\nConnection: close\r\nContent-Length: " + std::to_string(reply_body.size()) +
                                 "\r\n\r\n" + reply_body;
        send_all(cfd, resp);
    }};
    return rc;
}

TEST(LlmClientIntegration, PostStreamSendsToolsArrayAndToolChoice)
{
    const std::string sse = openai_sse({R"json({"choices":[{"delta":{"content":"ok"}}]})json"});
    std::string captured_body;
    auto cap = make_raw_capture_server(sse, captured_body);
    ASSERT_NE(cap.port, 0);

    ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(cap.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 16;

    LlmClient client;
    const std::string tools_json = R"json([{"type":"function","function":{"name":"run_command","description":"run","parameters":{}}}])json";
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {}, tools_json);
    if (cap.worker.joinable()) cap.worker.join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    EXPECT_NE(captured_body.find("\"tools\":["), std::string::npos) << captured_body;
    EXPECT_NE(captured_body.find("\"tool_choice\":\"auto\""), std::string::npos) << captured_body;
}

TEST(LlmClient, ChatMessagesJsonSerializesToolCallIdAndToolCalls)
{
    const std::vector<ChatMessage> msgs = {
        {.role = "user", .content = "ping"},
        {.role = "assistant", .content = "calling", .tool_calls_json = R"json([{"id":"call_9","type":"function","function":{"name":"echo","arguments":"{}"}}])json"},
        {.role = "tool", .content = "echo: ok", .tool_call_id = "call_9"},
    };
    const auto json = chat_messages_json(msgs);
    EXPECT_NE(json.find("\"role\":\"tool\""), std::string::npos);
    EXPECT_NE(json.find("\"tool_call_id\":\"call_9\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"tool_calls\":[{\"id\":\"call_9\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"role\":\"assistant\""), std::string::npos);
}

TEST(LlmClient, ChatMessagesJsonEmptyAssistantContentIsNullWithToolCalls)
{
    // OpenAI / GigaChat converters reject 422 the `"content":""` +
    // `"tool_calls":[...]` combination: an assistant message whose text is
    // empty but which carries tool_calls MUST serialize `"content":null`.
    const std::vector<ChatMessage> msgs = {
        {.role = "assistant", .content = "", .tool_calls_json = R"json([{"id":"call_9","type":"function","function":{"name":"echo","arguments":"{}"}}])json"},
    };
    const auto json = chat_messages_json(msgs);
    EXPECT_NE(json.find("\"role\":\"assistant\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"content\":null"), std::string::npos) << json;
    EXPECT_EQ(json.find("\"content\":\"\""), std::string::npos) << json;
    EXPECT_NE(json.find("\"tool_calls\":[{\"id\":\"call_9\",\"type\":\"function\",\"function\":{\"name\":\"echo\",\"arguments\":\"{}\"}}]"), std::string::npos) << json;

    // Non-empty assistant content and tool messages keep the JSON string.
    const std::vector<ChatMessage> with_text = {
        {.role = "assistant", .content = "calling", .tool_calls_json = R"json([{"id":"call_9","type":"function","function":{"name":"echo","arguments":"{}"}}])json"},
        {.role = "tool", .content = R"json({"result":"ok"})json", .tool_call_id = "call_9", .name = "echo"},
    };
    const auto json2 = chat_messages_json(with_text);
    EXPECT_NE(json2.find("\"content\":\"calling\""), std::string::npos) << json2;
    EXPECT_NE(json2.find("\"content\":\"{\\\"result\\\":\\\"ok\\\"}\""), std::string::npos) << json2;
    EXPECT_EQ(json2.find("\"content\":null"), std::string::npos) << json2;
}

TEST(LlmClientIntegration, DirectMockServerStreamingToolCalls)
{
    const std::string sse = openai_sse({
        R"json({"choices":[{"delta":{"content":"ok","tool_calls":[{"index":0,"id":"call_7","function":{"name":"run_comm","arguments":"{\"cmd\":\""}}]}}]})json",
        R"json({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"name":"and","arguments":"git status\"}"}}]}}]})json",
    });
    auto ms = make_mock_server(sse);
    ASSERT_NE(ms.port, 0);

    ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(ms.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 16;

    std::vector<std::string> tokens;
    int finished_cb = 0;
    LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json",
                                  [&](std::string_view delta, bool finished) {
                                      if (!delta.empty()) tokens.push_back(std::string{delta});
                                      if (finished) ++finished_cb;
                                  });
    ms.server->stop(); ms.server->join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    EXPECT_EQ(res.assistant.content, "ok");
    ASSERT_EQ(res.assistant.tool_calls.size(), 1u);
    EXPECT_EQ(res.assistant.tool_calls[0].id, "call_7");
    EXPECT_EQ(res.assistant.tool_calls[0].name, "run_command");
    EXPECT_EQ(res.assistant.tool_calls[0].arguments_json, R"json({"cmd":"git status"})json");
    EXPECT_FALSE(res.assistant.tool_calls[0].malformed_json);
    EXPECT_FALSE(res.tool_calls_malformed);
    EXPECT_GT(tokens.size(), 0u);         // on_token fired per data payload, in wire order
    EXPECT_EQ(finished_cb, 1);            // terminal callback exactly once
}

TEST(LlmClientIntegration, TransparentHttpProxyPath)
{
    const std::string sse = openai_sse({
        R"json({"choices":[{"delta":{"content":"via-proxy"}}]})json",
    });
    auto proxy_ms = make_mock_server(sse);   // the "proxy" speaks SSE itself
    ASSERT_NE(proxy_ms.port, 0);

    // A bogus origin host that must NOT be dialed — the request line goes to
    // the proxy in absolute form (transparent mode, http base_url).
    ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:9999/v1/chat/completions";
    prof.proxy_url = "http://127.0.0.1:" + std::to_string(proxy_ms.port);
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 8;

    // HarnessConfig overlay is NOT consulted when per-profile proxy_url is set.
    HarnessConfig cfg{}; cfg.proxy_url = "http://nope:1";
    EXPECT_EQ(effective_proxy_url(cfg, prof), "http://127.0.0.1:" + std::to_string(proxy_ms.port));

    int finished_cb = 0;
    LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json",
                                  [&](std::string_view, bool finished) { if (finished) ++finished_cb; });
    proxy_ms.server->stop(); proxy_ms.server->join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    EXPECT_EQ(res.assistant.content, "via-proxy");
    EXPECT_EQ(finished_cb, 1);
}

TEST(LlmClientIntegration, FailFastOnWireAndSocks5OutOfScope)
{
    const std::string sse = openai_sse({
        R"json({"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"name":"bad","arguments":"{\"a\":"}}]}}]})json",
    });
    auto ms = make_mock_server(sse);
    ASSERT_NE(ms.port, 0);

    ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(ms.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 16;

    LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {});
    ms.server->stop(); ms.server->join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.assistant.saw_error);
    ASSERT_EQ(res.assistant.tool_calls.size(), 1u);
    EXPECT_TRUE(res.assistant.tool_calls[0].malformed_json);
    EXPECT_TRUE(res.tool_calls_malformed);                 // Fail-Fast tripwire on the result
    EXPECT_EQ(res.assistant.tool_calls[0].name, "bad");
    EXPECT_EQ(res.assistant.tool_calls[0].arguments_json, R"json({"a":)json");

    // SOCKS5 URLs are typed out-of-scope errors in Wave 4.1, never a mis-dial.
    ProviderProfile socks;
    socks.name = "worker"; socks.base_url = "http://127.0.0.1:9999/v1/chat/completions";
    socks.proxy_url = "socks5h://127.0.0.1:1080"; socks.model = "m"; socks.timeout_ms = 1000;
    auto socks_res = client.post_stream(socks, R"json([{"role":"user","content":"x"}])json", {});
    EXPECT_FALSE(socks_res.error_text.empty());
    EXPECT_NE(socks_res.error_text.find("SOCKS5"), std::string::npos);
}

TEST(LlmClient, ChatMessagesJsonGigaChatMultiTurnToolShape)
{
    // The exact four-message shape of the SECOND step of a tool conversation
    // (system + user + assistant carrying tool_calls + tool result) — the turn
    // that used to earn HTTP 422 from the GigaChat / Cloud.ru converter.
    // Contract pinned here so any serialization drift is caught offline:
    //   * assistant empty text with tool_calls => `"content":null` (never `""`);
    //   * tool result content is a JSON-object string, never the null literal;
    //   * correlation fields `tool_call_id` + `name` (GigaChat function name)
    //     ride on the tool role and are omitted when empty (a bare
    //     `"tool_call_id":""` / `"name":""` is a strict-gateway 422);
    //   * `arguments` inside tool_calls stays a JSON string (OpenAI canon).
    const std::vector<ChatMessage> msgs = {
        {.role = "system", .content = "You are a coding agent."},
        {.role = "user", .content = "ping"},
        {.role = "assistant", .content = "", .tool_calls_json = R"json([{"id":"call_1","type":"function","function":{"name":"echo_tool","arguments":"{}"}}])json"},
        {.role = "tool", .content = R"json({"result":"echo: ok"})json", .tool_call_id = "call_1", .name = "echo_tool"},
    };
    const auto json = chat_messages_json(msgs);
    EXPECT_NE(json.find(R"json({"role":"system","content":"You are a coding agent."})json"), std::string::npos) << json;
    EXPECT_NE(json.find(R"json({"role":"user","content":"ping"})json"), std::string::npos) << json;
    EXPECT_NE(json.find(R"json({"role":"assistant","content":null,"tool_calls":[{"id":"call_1","type":"function","function":{"name":"echo_tool","arguments":"{}"}}]})json"), std::string::npos)
        << json;
    EXPECT_NE(json.find(R"json({"role":"tool","content":"{\"result\":\"echo: ok\"}","tool_call_id":"call_1","name":"echo_tool"})json"), std::string::npos)
        << json;
    // No empty-value noise anywhere in the serialized array.
    EXPECT_EQ(json.find(R"json("tool_call_id":"")json"), std::string::npos) << json;
    EXPECT_EQ(json.find(R"json("name":"")json"), std::string::npos) << json;
    EXPECT_EQ(json.find(R"json("content":""")json"), std::string::npos) << json;
    // The tool result content must never be the JSON null literal.
    EXPECT_EQ(json.find(R"json("role":"tool","content":null")json"), std::string::npos) << json;
}

// --- 4. CONNECT tunnel handshake (https base_url through an http proxy) -------
// Minimal raw TCP acceptor replying "HTTP/1.1 200 Connection established";
// exercises the dial() CONNECT branch (proxy side bound on port 0).

TEST(LlmClientIntegration, ConnectTunnelHandshakeThroughProxy)
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(listen_fd, 0);
    const int on = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    ASSERT_EQ(::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)), 0);
    socklen_t addr_len = sizeof(addr);
    ::getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len);
    const std::uint16_t proxy_port = ::ntohs(addr.sin_port);
    ASSERT_EQ(::listen(listen_fd, 4), 0);

    std::atomic<bool> handled{false};
    std::thread acceptor([listen_fd, &handled] {
        struct sockaddr_in c {};
        socklen_t clen = sizeof(c);
        const int cfd = ::accept4(listen_fd, reinterpret_cast<struct sockaddr*>(&c), &clen, SOCK_CLOEXEC);
        if (cfd < 0) return;
        Fd g{cfd};
        char buf[512];
        std::string req;
        struct timeval tv {}; tv.tv_sec = 1; tv.tv_usec = 0;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        for (;;) {
            const auto n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<std::size_t>(n));
            if (req.find("\r\n\r\n") != std::string::npos) break;
        }
        EXPECT_NE(req.find("CONNECT 127.0.0.1:443 HTTP/1.1\r\n"), std::string::npos);
        send_all(cfd, "HTTP/1.1 200 Connection established\r\n\r\n");
        handled.store(true);
        // the client then closes: the post_stream budget expires harmlessly.
    });

    ProviderProfile prof;
    prof.name = "worker"; prof.base_url = "https://127.0.0.1:443/v1/chat/completions";
    prof.proxy_url = "http://127.0.0.1:" + std::to_string(proxy_port);
    prof.model = "mock-1"; prof.timeout_ms = 2000; prof.temperature = 0; prof.max_tokens = 4;

    LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"x"}])json", {});
    acceptor.join();
    ::close(listen_fd);

    EXPECT_TRUE(handled.load()) << "CONNECT handshake was not performed";
    // A successful CONNECT tunnel is immediately wrapped in TLS by the https
    // client (Wave 4.3). The raw mock proxy never speaks TLS, so the attempt
    // must fail with a typed TLS error — not a crash and not a mis-dial to
    // the origin (the mock proxy is 127.0.0.1:<proxy_port>, never the origin).
    EXPECT_NE(res.error_text.find("TLS"), std::string::npos) << res.error_text;
}
// --- Wave 4.3: client-side RPM throttle (min_request_interval_ms) ----------------

namespace {

// Scripted per-call-status mock (this TU only): bodies[idx] rides an explicit
// HTTP status from statuses[idx] (default 200) so a real "429 Too Many
// Requests" status line reaches the client's status parser.
struct ScriptedMock429 {
    std::vector<std::string> bodies;
    std::vector<int> statuses;
    std::atomic<int> calls{0};
};

struct MockServer429 {
    web::Router router;
    std::unique_ptr<taipan::http1::Http1Server> server;
    std::uint16_t port{0};
};

[[nodiscard]] static auto make_scripted_server_429(std::shared_ptr<ScriptedMock429> script) -> MockServer429
{
    MockServer429 ms;
    ms.router.use([script](web::RequestHead& head, web::ByteStream&, web::AbortSignal&, web::Router::NextFn& next)
                  -> web::RawResponse {
        if (head.method == web::HttpMethod::Post && head.path == "/v1/chat/completions") {
            const int idx = script->calls.fetch_add(1, std::memory_order_relaxed);
            const int last = static_cast<int>(script->bodies.size()) - 1;
            const int status = script->statuses.empty() ? 200
                              : (idx < static_cast<int>(script->statuses.size()) ? script->statuses[idx] : 200);
            return web::RawResponse{status, {{"Content-Type", "text/event-stream"}}, script->bodies[std::min(idx, last)]};
        }
        return next();
    });
    ms.server = std::make_unique<taipan::http1::Http1Server>(ms.router);
    ms.server->start(0);
    ms.port = ms.server->bound_port();
    return ms;
}

} // namespace

TEST(Config, ProviderMinRequestIntervalRoundTrips)
{
    const std::string doc = R"json({"worker":{"name":"worker","base_url":"http://127.0.0.1:9999/v1/chat/completions","api_key_env":"K","model":"m","proxy_url":"","timeout_ms":5000,"temperature":0,"max_tokens":4,"min_request_interval_ms":2500}})json";
    auto r = taipan::llm::parse_harness_config(doc);
    ASSERT_TRUE(r);
    EXPECT_EQ(r->worker.min_request_interval_ms, 2500);

    taipan::llm::HarnessConfig c;
    c.worker.name = "w"; c.worker.base_url = "http://h:1"; c.worker.api_key_env = "k";
    c.worker.model = "m"; c.worker.timeout_ms = 1; c.worker.temperature = 0; c.worker.max_tokens = 1;
    c.worker.min_request_interval_ms = 2500;
    const auto round = taipan::llm::harness_config_to_json(c);
    auto r2 = taipan::llm::parse_harness_config(round);
    ASSERT_TRUE(r2);
    EXPECT_EQ(r2->worker.min_request_interval_ms, 2500);
}

TEST(LlmClientIntegration, MinRequestIntervalGatesConsecutivePosts)
{
    const std::string sse = openai_sse({R"json({"choices":[{"delta":{"content":"one"}}]})json"});
    auto ms = make_mock_server(sse);
    ASSERT_NE(ms.port, 0);

    taipan::llm::ProviderProfile prof;
    prof.name = "throttled";
    prof.base_url = "http://127.0.0.1:" + std::to_string(ms.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 4;
    prof.min_request_interval_ms = 350;

    taipan::llm::LlmClient client;
    const auto t0 = std::chrono::steady_clock::now();
    auto r1 = client.post_stream(prof, R"json([{"role":"user","content":"a"}])json", {});
    ASSERT_TRUE(r1.error_text.empty()) << r1.error_text;
    auto r2 = client.post_stream(prof, R"json([{"role":"user","content":"b"}])json", {});
    ASSERT_TRUE(r2.error_text.empty()) << r2.error_text;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

    // Two requests gated by a 350 ms slot must be >= ~350 ms apart wall-clock.
    EXPECT_GE(elapsed, 280) << "rate slot did not hold: elapsed=" << elapsed << "ms";
    ms.server->stop(); ms.server->join();
}

TEST(LlmClientIntegration, Http429GetsExponentialBackoffRetries)
{
    // First two POSTs: real "429 Too Many Requests" status line, empty body.
    // Third POST: SSE content. The client must back off and retry up to 3x.
    auto script = std::make_shared<ScriptedMock429>();
    script->statuses = {429, 429, 200};
    script->bodies = {std::string{}, std::string{},
                      openai_sse({R"json({"choices":[{"delta":{"content":"after-429"}}]})json"})};
    auto ms = make_scripted_server_429(script);
    ASSERT_NE(ms.port, 0);

    taipan::llm::ProviderProfile prof;
    prof.name = "retry429";
    prof.base_url = "http://127.0.0.1:" + std::to_string(ms.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 8000; prof.temperature = 0; prof.max_tokens = 8;

    taipan::llm::LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {});
    ms.server->stop(); ms.server->join();

    EXPECT_EQ(script->calls.load(), 3);
    EXPECT_EQ(res.http_status, 200);
    EXPECT_EQ(res.assistant.content, "after-429");
}

// --- 5. in-memory self-signed cert (no disk, no openssl CLI) -------------------
// Wave 4.3 HTTPS mock: a TLS server on 127.0.0.1:port 0 with a self-signed
// cert generated purely through the OpenSSL API; the client connects with
// ProviderProfile::tls_verify_peer = false (the only sanctioned opt-out,
// exercised by this test path) and speaks real TLS over the non-blocking fd.

namespace {

struct SslCtxDeleter {
    void operator()(SSL_CTX* p) const noexcept { if (p) ::SSL_CTX_free(p); }
};
struct SslDeleter {
    void operator()(SSL* p) const noexcept { if (p) ::SSL_free(p); }
};
struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const noexcept { if (p) ::EVP_PKEY_free(p); }
};
struct X509Deleter {
    void operator()(X509* p) const noexcept { if (p) ::X509_free(p); }
};
struct EvpPkeyCtxDeleter {
    void operator()(EVP_PKEY_CTX* p) const noexcept { if (p) ::EVP_PKEY_CTX_free(p); }
};

using SslCtxPtr = std::unique_ptr<SSL_CTX, SslCtxDeleter>;
using SslPtr = std::unique_ptr<SSL, SslDeleter>;
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;

struct SelfSignedCert {
    EvpPkeyPtr key;
    X509Ptr cert;
};

[[nodiscard]] static auto make_self_signed_cert() -> SelfSignedCert
{
    SelfSignedCert out;
    EvpPkeyCtxPtr kctx{::EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr)};
    if (!kctx) return out;
    if (::EVP_PKEY_keygen_init(kctx.get()) <= 0) return out;
    ::EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048);
    EVP_PKEY* pkey = nullptr;
    if (::EVP_PKEY_keygen(kctx.get(), &pkey) <= 0 || !pkey) return out;
    out.key.reset(pkey);

    out.cert.reset(::X509_new());
    if (!out.cert) return out;
    ::X509_set_version(out.cert.get(), 2);
    ::ASN1_INTEGER_set(::X509_get_serialNumber(out.cert.get()), 1);
    ::X509_gmtime_adj(::X509_get_notBefore(out.cert.get()), 0);
    ::X509_gmtime_adj(::X509_get_notAfter(out.cert.get()), 3600);
    ::X509_set_pubkey(out.cert.get(), out.key.get());
    X509_NAME* name = ::X509_get_subject_name(out.cert.get());
    ::X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                 reinterpret_cast<const unsigned char*>("127.0.0.1"), -1, -1, 0);
    ::X509_set_issuer_name(out.cert.get(), name);
    if (::X509_sign(out.cert.get(), out.key.get(), ::EVP_sha256()) <= 0) {
        out.cert.reset();
        out.key.reset();
    }
    return out;
}

[[nodiscard]] static constexpr auto reason_phrase(int status) noexcept -> const char*
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 500: return "Internal Server Error";
    default: return "Status";
    }
}

struct HttpsMock {
    SslCtxPtr ctx;
    std::atomic<int> listen_fd{-1};
    std::uint16_t port{0};
    std::atomic<bool> stop{false};
    std::thread worker;

    HttpsMock() noexcept = default;
    ~HttpsMock()
    {
        stop.store(true, std::memory_order_release);
        const int fd = listen_fd.exchange(-1, std::memory_order_acq_rel);
        if (fd >= 0) ::close(fd);
        if (worker.joinable()) worker.join();
    }
    HttpsMock(const HttpsMock&) = delete;
    HttpsMock& operator=(const HttpsMock&) = delete;
    HttpsMock(HttpsMock&&) = delete;
    HttpsMock& operator=(HttpsMock&&) = delete;
};

[[nodiscard]] static auto make_https_mock(const std::string& sse, int status = 200, bool chunked = false) -> std::unique_ptr<HttpsMock>
{
    auto ms = std::make_unique<HttpsMock>();
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) throw std::runtime_error("https mock: socket() failed");
    const int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        throw std::runtime_error("https mock: bind() failed");
    }
    socklen_t addr_len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len);
    ms->port = ::ntohs(addr.sin_port);
    if (::listen(fd, 4) < 0) {
        ::close(fd);
        throw std::runtime_error("https mock: listen() failed");
    }
    struct timeval rt {};
    rt.tv_usec = 150'000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof(rt));
    ms->listen_fd.store(fd, std::memory_order_release);

    ms->ctx.reset(::SSL_CTX_new(::TLS_server_method()));
    if (!ms->ctx) {
        ::close(fd);
        throw std::runtime_error("https mock: SSL_CTX_new failed");
    }
    auto cert = make_self_signed_cert();
    if (!cert.cert || !cert.key) {
        ::close(fd);
        throw std::runtime_error("https mock: self-signed cert generation failed");
    }
    if (::SSL_CTX_use_certificate(ms->ctx.get(), cert.cert.get()) <= 0 ||
        ::SSL_CTX_use_PrivateKey(ms->ctx.get(), cert.key.get()) <= 0) {
        ::close(fd);
        throw std::runtime_error("https mock: SSL_CTX_use_certificate/PrivateKey failed");
    }

    ms->worker = std::thread{[fd, ctx = ms->ctx.get(), sse, status, chunked, &stop = ms->stop] {
        struct ListenGuard {
            int fd;
            ~ListenGuard() noexcept { if (fd >= 0) ::close(fd); }
        } lg{fd};
        while (!stop.load(std::memory_order_acquire)) {
            struct sockaddr_in c {};
            socklen_t clen = sizeof(c);
            const int cfd = ::accept4(fd, reinterpret_cast<struct sockaddr*>(&c), &clen, SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                break;
            }
            std::thread{[cfd, ctx, sse, status, chunked] {
                struct ConnGuard {
                    int fd;
                    ~ConnGuard() noexcept { if (fd >= 0) ::close(fd); }
                } cg{cfd};
                std::unique_ptr<SSL, SslDeleter> ssl{::SSL_new(ctx)};
                if (!ssl) return;
                ::SSL_set_fd(ssl.get(), cfd);
                if (::SSL_accept(ssl.get()) <= 0) return;
                char buf[4096];
                std::string req;
                struct timeval tv {};
                tv.tv_sec = 1;
                ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                for (;;) {
                    const int n = ::SSL_read(ssl.get(), buf, sizeof(buf));
                    if (n <= 0) break;
                    req.append(buf, static_cast<std::size_t>(n));
                    if (req.find("\r\n\r\n") != std::string::npos) break;
                }
                const std::string body = sse;
                std::string resp;
                if (chunked) {
                    std::string chunks;
                    for (std::size_t off = 0; off < body.size(); ) {
                        const auto n = std::min<std::size_t>(body.size() - off, 7);
                        chunks += std::to_string(n) + "\r\n" + body.substr(off, n) + "\r\n";
                        off += n;
                    }
                    chunks += "0\r\n\r\n";
                    resp = "HTTP/1.1 " + std::to_string(status) + " " + reason_phrase(status) +
                           "\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
                           "Connection: close\r\nTransfer-Encoding: chunked\r\n\r\n" + chunks;
                } else {
                    std::string head = "HTTP/1.1 " + std::to_string(status) + " " + reason_phrase(status) +
                                       "\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
                                       "Connection: close\r\nContent-Length: " +
                                       std::to_string(body.size()) + "\r\n\r\n";
                    resp = head + body;
                }
                for (int sent = 0; sent < static_cast<int>(resp.size()); ) {
                    const int r = ::SSL_write(ssl.get(), resp.data() + sent, static_cast<int>(resp.size()) - sent);
                    if (r <= 0) break;
                    sent += r;
                }
            }}.detach();
        }
    }};
    return ms;
}

} // namespace

TEST(LlmClientIntegration, HttpsMockServerStreamingToolCalls)
{
    const std::string sse = openai_sse({
        R"json({"choices":[{"delta":{"content":"ok","tool_calls":[{"index":0,"id":"call_7","function":{"name":"run_comm","arguments":"{\"cmd\":\"x\"}"}}]}}]})json",
    });
    auto ms = make_https_mock(sse);
    ASSERT_NE(ms->port, 0);

    taipan::llm::ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "https://127.0.0.1:" + std::to_string(ms->port) + "/v1/chat/completions";
    prof.model = "mock-1";
    prof.timeout_ms = 2500;
    prof.temperature = 0;
    prof.max_tokens = 16;
    prof.tls_verify_peer = false;   // self-signed mock cert: the only sanctioned opt-out

    std::vector<std::string> tokens;
    int finished_cb = 0;
    taipan::llm::LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json",
                                  [&](std::string_view delta, bool finished) {
                                      if (!delta.empty()) tokens.push_back(std::string{delta});
                                      if (finished) ++finished_cb;
                                  });

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    EXPECT_EQ(res.assistant.content, "ok");
    ASSERT_EQ(res.assistant.tool_calls.size(), 1u);
    EXPECT_EQ(res.assistant.tool_calls[0].id, "call_7");
    EXPECT_EQ(res.assistant.tool_calls[0].name, "run_comm");
    EXPECT_EQ(res.assistant.tool_calls[0].arguments_json, R"json({"cmd":"x"})json");
    EXPECT_FALSE(res.assistant.tool_calls[0].malformed_json);
    EXPECT_FALSE(res.tool_calls_malformed);
    EXPECT_GT(tokens.size(), 0u);         // on_token fired per data payload, in wire order
    EXPECT_EQ(finished_cb, 1);            // terminal callback exactly once
}

TEST(LlmClientIntegration, HttpsMockServer400BodyReachesErrorText)
{
    const std::string body = R"json({"error":{"message":"bad request cause","type":"invalid_request"}})json";
    auto ms = make_https_mock(body, 400);
    ASSERT_NE(ms->port, 0);

    taipan::llm::ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "https://127.0.0.1:" + std::to_string(ms->port) + "/v1/chat/completions";
    prof.model = "mock-1";
    prof.timeout_ms = 2500;
    prof.temperature = 0;
    prof.max_tokens = 4;
    prof.tls_verify_peer = false;

    taipan::llm::LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {});

    EXPECT_EQ(res.http_status, 400);
    EXPECT_NE(res.error_text.find("HTTP 400"), std::string::npos) << res.error_text;
    // The first ~200 body bytes (control chars stripped) surface in error_text.
    EXPECT_NE(res.error_text.find("bad request cause"), std::string::npos) << res.error_text;
}

TEST(LlmClientIntegration, HttpsMockServer422ChunkedBodyReachesErrorText)
{
    const std::string body = R"json({"error":{"message":"validation failed: content must be object","type":"invalid_request"}})json";
    auto ms = make_https_mock(body, 422, true /* chunked */);
    ASSERT_NE(ms->port, 0);

    taipan::llm::ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "https://127.0.0.1:" + std::to_string(ms->port) + "/v1/chat/completions";
    prof.model = "mock-1";
    prof.timeout_ms = 2500;
    prof.temperature = 0;
    prof.max_tokens = 4;
    prof.tls_verify_peer = false;

    taipan::llm::LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {});

    EXPECT_EQ(res.http_status, 422);
    EXPECT_NE(res.error_text.find("HTTP 422"), std::string::npos) << res.error_text;
    // The chunked Transfer-Encoding body must be decoded before the snippet is
    // taken: the real server message surfaces, not the "7"/"0" chunk sizes.
    EXPECT_NE(res.error_text.find("validation failed"), std::string::npos) << res.error_text;
    EXPECT_EQ(res.error_text.find("0\r\n\r\n"), std::string::npos) << res.error_text;
}

// Raw one-shot TCP mock that splits a chunked 422 body across TWO separate
// send() calls: the first write carries the status line + the JSON chunks
// (deliberately ending mid-chunk, without the closing CRLF of the last
// data chunk), the second write — after a 1.2 s pause that is LONGER than
// the client's 600 ms shared budget — carries the missing CRLF plus the
// `0\r\n\r\n` terminator, exactly the Cloud.ru / GigaChat gateway shape
// that used to surface the raw "0" instead of the decoded error JSON.

[[nodiscard]] static auto make_raw_chunked_422_twosend_server(const std::string& body, std::uint16_t& port, std::uint64_t gap_us = 1'200'000) -> std::thread
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) throw std::runtime_error("raw chunked 422 mock: socket() failed");
    const int on = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(listen_fd);
        throw std::runtime_error("raw chunked 422 mock: bind() failed");
    }
    socklen_t addr_len = sizeof(addr);
    ::getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len);
    port = ::ntohs(addr.sin_port);
    if (::listen(listen_fd, 4) < 0) {
        ::close(listen_fd);
        throw std::runtime_error("raw chunked 422 mock: listen() failed");
    }

    return std::thread{[listen_fd, body, gap_us] {
        struct ListenGuard { int fd; ~ListenGuard() noexcept { ::close(fd); } } lg{listen_fd};
        struct sockaddr_in c {};
        socklen_t clen = sizeof(c);
        const int cfd = ::accept4(listen_fd, reinterpret_cast<struct sockaddr*>(&c), &clen, SOCK_CLOEXEC);
        if (cfd < 0) return;
        struct ConnGuard { int fd; ~ConnGuard() noexcept { ::close(fd); } } cg{cfd};
        char buf[4096];
        std::string req;
        struct timeval tv {};
        tv.tv_sec = 3; tv.tv_usec = 0;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        for (;;) {
            const int n = ::recv(cfd, buf, sizeof(buf), 0);
            if (n <= 0) return;
            req.append(buf, static_cast<std::size_t>(n));
            if (req.find("\r\n\r\n") != std::string::npos) break;
        }
        // chunked framing: 7-byte chunks + the `0\r\n\r\n` terminator
        std::string chunks;
        for (std::size_t off = 0; off < body.size(); ) {
            const auto n = std::min<std::size_t>(body.size() - off, 7);
            chunks += std::to_string(n) + "\r\n" + body.substr(off, n) + "\r\n";
            off += n;
        }
        chunks += "0\r\n\r\n";
        // Split the wire so the terminator (and the last chunk's closing
        // CRLF) ride a SECOND send() 1.2 s after the first — the client's
        // 600 ms shared budget is already spent between the two writes.
        const std::string head = "HTTP/1.1 422 Unprocessable Entity\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
                                 "Connection: close\r\nTransfer-Encoding: chunked\r\n\r\n";
        const std::string wire = head + chunks;
        const std::size_t split_at = wire.size() - 10;   // cut inside the last chunk's tail/CRLF
        const std::string send1 = wire.substr(0, split_at);
        const std::string send2 = wire.substr(split_at);
        struct timeval stv {};
        stv.tv_sec = 5; stv.tv_usec = 0;
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
        send_all(cfd, send1);
        ::usleep(static_cast<useconds_t>(gap_us));       // lands AFTER the budget
        send_all(cfd, send2);
        ::usleep(50'000);
    }};
}

TEST(Config, ProviderStreamRoundTrips)
{
    // Default backwards compatibility: absent "stream" => true (SSE deltas).
    auto r = taipan::llm::parse_provider_profile(R"json({"name":"w","base_url":"x","api_key_env":"k","model":"m","proxy_url":"","timeout_ms":1,"temperature":0,"max_tokens":1})json");
    ASSERT_TRUE(r) << config_error_name(r.error().kind);
    EXPECT_TRUE(r->stream);
    // Explicit false survives parsing and the hand-rolled serializer round-trip.
    auto r2 = taipan::llm::parse_provider_profile(R"json({"name":"w","base_url":"x","api_key_env":"k","model":"m","proxy_url":"","timeout_ms":1,"temperature":0,"max_tokens":1,"stream":false})json");
    ASSERT_TRUE(r2);
    EXPECT_FALSE(r2->stream);
    EXPECT_NE(taipan::llm::provider_profile_to_json(*r2).find("\"stream\":false"), std::string::npos);
    taipan::llm::HarnessConfig c;
    c.worker.name = "w"; c.worker.base_url = "http://h:1"; c.worker.api_key_env = "k";
    c.worker.model = "m"; c.worker.timeout_ms = 1; c.worker.temperature = 0; c.worker.max_tokens = 1;
    auto round = taipan::llm::harness_config_to_json(c);
    EXPECT_NE(round.find("\"stream\":true"), std::string::npos) << round;
    auto r3 = taipan::llm::parse_harness_config(round);
    ASSERT_TRUE(r3);
    EXPECT_TRUE(r3->worker.stream);
}

TEST(LlmClientIntegration, NonStreamingJsonBodyParsesContentReasoningAndToolCalls)
{
    // stream:false: the peer returns ONE plain JSON Chat Completion body
    // (Content-Type: application/json), not an SSE stream. The client must
    // walk choices[0].message and fire on_token exactly ONCE (finished=true).
    const std::string body = R"json({"id":"chatcmpl-1","object":"chat.completion","choices":[{"index":0,"message":{"role":"assistant","content":"ok","reasoning_content":"thinking","tool_calls":[{"id":"call_7","type":"function","function":{"name":"run_comm","arguments":"{\"cmd\":\"git status\"}"}}]},"finish_reason":"tool_calls"}]})json";
    auto ms = make_mock_server(body, "application/json");
    ASSERT_NE(ms.port, 0);

    ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(ms.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 16;
    prof.stream = false;

    std::vector<std::string> tokens;
    int finished_cb = 0;
    LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json",
                                  [&](std::string_view delta, bool finished) {
                                      if (!delta.empty()) tokens.push_back(std::string{delta});
                                      if (finished) ++finished_cb;
                                  });
    ms.server->stop(); ms.server->join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    EXPECT_EQ(res.assistant.content, "ok");
    EXPECT_EQ(res.assistant.reasoning_content, "thinking");
    EXPECT_TRUE(res.assistant.stream_finished);
    ASSERT_EQ(res.assistant.tool_calls.size(), 1u);
    EXPECT_EQ(res.assistant.tool_calls[0].id, "call_7");
    EXPECT_EQ(res.assistant.tool_calls[0].name, "run_comm");
    EXPECT_EQ(res.assistant.tool_calls[0].arguments_json, R"json({"cmd":"git status"})json");
    EXPECT_FALSE(res.assistant.tool_calls[0].malformed_json) << "balanced JSON must NOT be flagged";
    EXPECT_FALSE(res.tool_calls_malformed);
    EXPECT_EQ(tokens.size(), 0u);             // no SSE delta stream in this mode
    EXPECT_EQ(finished_cb, 1);                // terminal callback exactly once
    // The request body must carry "stream":false (Cloud.ru / GigaChat 422 fix).
    // Captured via the raw server is unnecessary here: build_request is covered
    // by the Config round-trip plus Http422 tests; the body flag is asserted
    // by NonStreamingRequestBodyCarriesStreamFalse below.
}

TEST(LlmClientIntegration, NonStreamingJsonBodyFailFastMalformedToolArguments)
{
    // stream:false + tool_calls whose function.arguments is NOT a complete JSON
    // value: the same Fail-Fast tripwire as the SSE path must fire — the whole
    // request becomes a model error, never a silently truncated tool call.
    const std::string body = R"json({"choices":[{"index":0,"message":{"role":"assistant","content":"","tool_calls":[{"id":"call_9","type":"function","function":{"name":"bad","arguments":"{\"a\":)"}}]}}]})json";
    auto ms = make_mock_server(body, "application/json");
    ASSERT_NE(ms.port, 0);

    ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(ms.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 16;
    prof.stream = false;

    LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {});
    ms.server->stop(); ms.server->join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    ASSERT_EQ(res.assistant.tool_calls.size(), 1u);
    EXPECT_EQ(res.assistant.tool_calls[0].name, "bad");
    const std::string expected_bad_args = "{\"a\":)";
    EXPECT_EQ(res.assistant.tool_calls[0].arguments_json, expected_bad_args) << "ARGS=[" << res.assistant.tool_calls[0].arguments_json << "]";
    EXPECT_TRUE(res.assistant.tool_calls[0].malformed_json) << "unbalanced arguments must trip Fail-Fast";
    EXPECT_TRUE(res.assistant.saw_error);
    EXPECT_TRUE(res.tool_calls_malformed);                 // Fail-Fast tripwire on the result
    EXPECT_TRUE(res.assistant.stream_finished);
}

TEST(LlmClientIntegration, StreamTrueJsonReplyIsParsedAsPlainJsonToo)
{
    // The "or" clause of the contract: even with stream:true (default), a peer
    // that answers application/json instead of text/event-stream (a gateway
    // ignoring the flag) is parsed as the plain JSON body — not fed to the
    // SSE parser, which would yield an empty assistant message.
    const std::string body = R"json({"choices":[{"index":0,"message":{"role":"assistant","content":"ignored-stream-flag","tool_calls":[{"id":"call_1","type":"function","function":{"name":"echo","arguments":"{}"}}]}}]})json";
    auto ms = make_mock_server(body, "application/json");
    ASSERT_NE(ms.port, 0);

    ProviderProfile prof;                       // stream defaults to true
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(ms.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 16;

    LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {});
    ms.server->stop(); ms.server->join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    EXPECT_EQ(res.assistant.content, "ignored-stream-flag");
    ASSERT_EQ(res.assistant.tool_calls.size(), 1u);
    EXPECT_EQ(res.assistant.tool_calls[0].id, "call_1");
    EXPECT_EQ(res.assistant.tool_calls[0].name, "echo");
    EXPECT_EQ(res.assistant.tool_calls[0].arguments_json, "{}");
    EXPECT_FALSE(res.assistant.tool_calls[0].malformed_json);
    EXPECT_FALSE(res.tool_calls_malformed);
    EXPECT_TRUE(res.assistant.stream_finished);
}

TEST(LlmClientIntegration, NonStreamingRequestBodyCarriesStreamFalse)
{
    // Raw one-shot capture: stream:false must put "stream":false (never true)
    // into the POST body and drop "Accept: text/event-stream" in favour of
    // "Accept: application/json".
    const std::string body = R"json({"choices":[{"index":0,"message":{"role":"assistant","content":"ok"}}]})json";
    std::string captured_body;
    std::string captured_head;
    auto cap = make_raw_capture_server_json(body, captured_body, captured_head);
    ASSERT_NE(cap.port, 0);

    ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(cap.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 16;
    prof.stream = false;

    LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {});
    if (cap.worker.joinable()) cap.worker.join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    EXPECT_NE(captured_body.find("\"stream\":false"), std::string::npos) << captured_body;
    EXPECT_EQ(captured_body.find("\"stream\":true"), std::string::npos) << captured_body;
    EXPECT_NE(captured_head.find("Accept: application/json"), std::string::npos) << captured_head;
    EXPECT_EQ(captured_head.find("Accept: text/event-stream"), std::string::npos) << captured_head;
    EXPECT_EQ(captured_head.find("Cache-Control: no-cache"), std::string::npos) << captured_head;
}

TEST(LlmClientIntegration, ToolsRequestForcesStreamFalseAndFloatTemperature)
{
    // The GigaChat / Cloud.ru foundation-models shim 422s the combination
    // "stream":true + a non-empty "tools" array, and it also 422s an integral
    // temperature literal ("temperature":0). The transport must therefore
    // force stream:false whenever tools ride on the request — regardless of
    // the profile's stream flag — and always serialize temperature as a JSON
    // number with a fractional part (0.700000 / 0.0), never a bare integer.
    const std::string body = R"json({"choices":[{"index":0,"message":{"role":"assistant","content":"ok"}}]})json";
    std::string captured_body;
    std::string captured_head;
    auto cap = make_raw_capture_server_json(body, captured_body, captured_head);
    ASSERT_NE(cap.port, 0);

    ProviderProfile prof;                       // stream defaults to true
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(cap.port) + "/v1/chat/completions";
    prof.model = "mock-1"; prof.timeout_ms = 2500; prof.temperature = 0; prof.max_tokens = 16;

    LlmClient client;
    const std::string tools = R"json([{"type":"function","function":{"name":"echo","description":"echo","parameters":{"type":"object","properties":{},"required":[]}}}])json";
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json",
                                  [](std::string_view /*delta*/, bool /*finished*/) {}, tools);
    if (cap.worker.joinable()) cap.worker.join();

    EXPECT_EQ(res.http_status, 200);
    EXPECT_TRUE(res.error_text.empty()) << res.error_text;
    EXPECT_NE(captured_body.find("\"stream\":false"), std::string::npos) << captured_body;
    EXPECT_EQ(captured_body.find("\"stream\":true"), std::string::npos) << captured_body;
    EXPECT_NE(captured_body.find("\"temperature\":0.0"), std::string::npos) << captured_body;
    EXPECT_NE(captured_body.find("\"tools\":["), std::string::npos) << captured_body;
    EXPECT_NE(captured_body.find("\"tool_choice\":\"auto\""), std::string::npos) << captured_body;
    EXPECT_NE(captured_head.find("Accept: application/json"), std::string::npos) << captured_head;
    EXPECT_EQ(captured_head.find("Accept: text/event-stream"), std::string::npos) << captured_head;
    EXPECT_EQ(captured_head.find("Cache-Control: no-cache"), std::string::npos) << captured_head;
}

TEST(LlmClientIntegration, Http422ChunkedBodyTwoSendsReachesErrorText)
{
    // Cloud.ru / GigaChat shape: the 422 body is `Transfer-Encoding: chunked`
    // and the gateway writes the JSON chunks in one send() and the trailing
    // `0\r\n\r\n` terminator in a SECOND send() 300 ms later — LONGER than the
    // client's 100 ms shared budget. The pre-fix loop broke on the first
    // epoll_wait timeout and decoded a truncated body (the raw "0" surfaced
    // in error_text); the fix keeps draining the error body until the
    // terminator lands.
    const std::string body = R"json({"error":{"message":"validation failed: content must be object","type":"invalid_request"}})json";
    std::uint16_t port = 0;
    auto worker = make_raw_chunked_422_twosend_server(body, port, 300'000 /* gap us */);
    ASSERT_NE(port, 0);

    taipan::llm::ProviderProfile prof;
    prof.name = "worker";
    prof.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
    prof.model = "mock-1";
    prof.timeout_ms = 100;          // shared budget is SHORTER than the 300 ms gap
    prof.temperature = 0;
    prof.max_tokens = 4;

    taipan::llm::LlmClient client;
    auto res = client.post_stream(prof, R"json([{"role":"user","content":"ping"}])json", {});
    if (worker.joinable()) worker.join();

    EXPECT_EQ(res.http_status, 422);
    EXPECT_NE(res.error_text.find("HTTP 422"), std::string::npos) << res.error_text;
    // The full decoded JSON error message must reach error_text — a lost last
    // chunk used to truncate `invalid_request`, and with an unread zero
    // chunk the raw "0" surfaced instead of any JSON at all.
    EXPECT_NE(res.error_text.find(body), std::string::npos) << res.error_text;
    EXPECT_NE(res.error_text.find("invalid_request"), std::string::npos) << res.error_text;
    EXPECT_NE(res.error_text.find("response body:"), std::string::npos) << res.error_text;
    EXPECT_EQ(res.error_text.find("0\r\n\r\n"), std::string::npos) << res.error_text;
    EXPECT_EQ(res.error_text.find("7\r\n"), std::string::npos) << res.error_text;
}
