// SPDX-License-Identifier: MIT
// libs/harness_core/src/mcp_client_plugin.cpp — Wave 4.3 live MCP client + hot-reload.
//
// Transport discipline (INTENTS.md §1/§2): the public headers of this layer stay
// socket-free; ALL POSIX surface (fork/exec/pipe for stdio children, raw TCP
// dial for streamable HTTP, setpgid + kill(-pgid,SIGKILL) hard-kill) lives in
// this TU — the same containment pattern as src/builtin_tools.cpp.
//
// Reflection-free TU: tool arguments are hand-parsed with the TU-internal
// json_scan helpers (AGENTS.md §4); inputSchema strings ride verbatim from the
// server's tools/list response, so no schema rung wakes up here.

#include "taipan/harness/mcp_client_plugin.hpp"

#include "taipan/harness/app_config.hpp"
#include "taipan/harness/mcp_client_url_parts.hpp"

#include "json_scan.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace taipan::harness {
namespace {

constexpr std::size_t kMaxConfigBytes = 64UL << 10;   // never a giant log (INTENTS.md §3)
constexpr std::chrono::milliseconds kMcpTimeout{5000};

// --- RAII fd / pipe / non-block helpers (mirrors src/builtin_tools.cpp) --------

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

struct pipe_fds { int rd{-1}; int wr{-1}; };

[[nodiscard]] inline auto make_pipe() -> std::expected<pipe_fds, std::string>
{
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) return std::unexpected("mcp pipe failed: " + std::string{std::strerror(errno)});
    return pipe_fds{fds[0], fds[1]};
}

inline void close_fd(int& fd) noexcept
{
    if (fd >= 0) { ::close(fd); fd = -1; }
}

inline void set_nonblock(int fd) noexcept
{
    if (fd >= 0) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

// All-or-nothing write with per-chunk epoll budget (no coroutine proxy, AGENTS
// §4). ::write works for both pipes and sockets; MSG_NOSIGNAL isn't needed for
// write(2). Never a blocking call without a timeout.
[[nodiscard]] inline auto write_all(int fd, std::string_view data, std::chrono::milliseconds budget) -> bool
{
    const int budget_ms = static_cast<int>(std::min<std::int64_t>(budget.count(), 120'000));
    int spent = 0;
    while (!data.empty()) {
        const auto n = ::write(fd, data.data(), data.size());
        if (n > 0) { data.remove_prefix(static_cast<std::size_t>(n)); continue; }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (spent >= budget_ms) return false;
            int ep = ::epoll_create1(EPOLL_CLOEXEC);
            if (ep < 0) return false;
            Fd ef{ep};
            epoll_event ev{};
            ev.events = EPOLLOUT;
            ev.data.fd = fd;
            if (::epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) < 0) return false;
            spent += ::epoll_wait(ep, &ev, 1, budget_ms - spent);
            continue;
        }
        return false;
    }
    return true;
}

// --- line buffering over a fd (stdio child stdout / HTTP body drain) -----------

[[nodiscard]] inline auto next_line(int fd, std::string& buf, std::chrono::milliseconds budget)
    -> std::optional<std::string>
{
    while (true) {
        if (const auto nl = buf.find('\n'); nl != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return line;
        }
        if (fd < 0) return std::nullopt;
        char scratch[4096];
        const auto n = ::read(fd, scratch, sizeof(scratch));
        if (n > 0) { buf.append(scratch, static_cast<std::size_t>(n)); continue; }
        if (n == 0) return std::nullopt;                   // EOF
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (budget.count() <= 0) return std::nullopt;
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
            budget -= std::chrono::milliseconds{5};
            continue;
        }
        return std::nullopt;
    }
}

[[nodiscard]] inline auto drain_body(int fd, std::chrono::milliseconds budget) -> std::string
{
    std::string out;
    while (fd >= 0) {
        char scratch[4096];
        const auto n = ::read(fd, scratch, sizeof(scratch));
        if (n > 0) { out.append(scratch, static_cast<std::size_t>(n)); continue; }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (budget.count() <= 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
            budget -= std::chrono::milliseconds{5};
            continue;
        }
        break;
    }
    return out;
}

// --- tiny URL split (client side; http only in Wave 4.3 scope) -----------------

[[nodiscard]] inline auto split_client_url(std::string_view u) -> McpClientUrlParts
{
    McpClientUrlParts p;
    if (u.starts_with("https://")) { p.scheme = "https"; u.remove_prefix(8); }
    else if (u.starts_with("http://")) { p.scheme = "http"; u.remove_prefix(7); }
    else { p.scheme = "http"; }
    if (const auto slash = u.find('/'); slash != std::string_view::npos) {
        p.path = std::string{u.substr(slash)};
        u = u.substr(0, slash);
    } else {
        p.path = "/mcp";
    }
    if (const auto colon = u.rfind(':'); colon != std::string_view::npos && colon + 1 < u.size()) {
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

// Non-blocking dial with an epoll budget; a hung MCP server can never block the
// harness (INTENTS.md §2.2).
struct DialOutcome { int fd{-1}; std::string error; };

[[nodiscard]] inline auto dial_client(const McpClientUrlParts& target, std::chrono::milliseconds budget) -> DialOutcome
{
    if (target.scheme == "https") {
        return {-1, "HTTPS MCP servers are out of scope for Wave 4.3 (plain HTTP /mcp only)"};
    }

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (::getaddrinfo(target.host.c_str(), std::to_string(target.port).c_str(), &hints, &res) != 0 || !res) {
        return {-1, "dns resolution failed for " + target.host};
    }
    struct addrinfo_guard { addrinfo* p; ~addrinfo_guard() { if (p) ::freeaddrinfo(p); } } g{res};

    const int fd = ::socket(res->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return {-1, "socket() failed"};
    Fd sock{fd};

    int ep = ::epoll_create1(EPOLL_CLOEXEC);
    if (ep < 0) return {-1, "epoll_create1 failed"};
    Fd epoll_fd{ep};

    if (::connect(fd, res->ai_addr, res->ai_addrlen) < 0 && errno != EINPROGRESS) {
        return {-1, "connect() failed for " + target.host + ":" + std::to_string(target.port)};
    }
    epoll_event ev{};
    ev.events = EPOLLOUT;
    ev.data.fd = fd;
    if (::epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) < 0) return {-1, "epoll_ctl(ADD) failed"};

    const int budget_ms = static_cast<int>(std::min<std::int64_t>(budget.count(), 120'000));
    const int ready = ::epoll_wait(ep, &ev, 1, budget_ms);
    if (ready <= 0) return {-1, "dial timeout (" + std::to_string(budget_ms) + "ms) to " + target.host};
    int so_error = 0;
    socklen_t len = sizeof(so_error);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) < 0 || so_error != 0) {
        return {-1, "connect refused (" + std::to_string(so_error) + ") for " + target.host};
    }
    return {sock.release(), {}};
}

// POST a JSON-RPC body once over the raw fd; returns the post-header body (the
// demo/realworld MCP servers reply a plain JSON body, not SSE, for tools calls).
[[nodiscard]] inline auto http_post_once(int fd, const McpClientUrlParts& target, std::string_view session_id,
                                         std::string_view body, std::chrono::milliseconds budget,
                                         std::string& set_session) -> std::string
{
    set_session.clear();

    std::string req;
    req += "POST " + target.path + " HTTP/1.1\r\n";
    req += "Host: " + target.host + "\r\n";
    req += "User-Agent: taipan-harness/0.3\r\n";
    req += "Content-Type: application/json\r\n";
    req += "Accept: application/json, text/event-stream\r\n";
    if (!session_id.empty()) req += "Mcp-Session-Id: " + std::string{session_id} + "\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "Connection: close\r\n\r\n";
    req += body;
    const int wr = write_all(fd, req, budget) ? 1 : 0;
    if (wr != 0) ::shutdown(fd, SHUT_WR);
    if (wr == 0) return {};

    set_nonblock(fd);
    std::string rd_buf;

    int status = 0;
    {
        auto line = next_line(fd, rd_buf, budget);
        if (!line) return {};
        const auto& status_line = *line;
        if (status_line.size() > 12 && status_line.starts_with("HTTP/") && status_line[8] == ' ') {
            status = (status_line[9] - '0') * 100 + (status_line[10] - '0') * 10 + (status_line[11] - '0');
        }
    }
    while (true) {
        auto line = next_line(fd, rd_buf, budget);
        if (!line) break;
        if (line->empty()) break;
        if (line->starts_with("Mcp-Session-Id:") || line->starts_with("mcp-session-id:")) {
            set_session = line->substr(14);
        }
    }
    (void)status;

    std::string body_out = drain_body(fd, budget);
    if (!set_session.empty() && set_session.front() == ' ') set_session.erase(0, 1);
    return body_out;
}

// --- envelope / response plumbing ----------------------------------------------

[[nodiscard]] inline auto rpc_envelope(int id, std::string_view method, std::string_view params_json) -> std::string
{
    std::string p = params_json.empty() ? "{}" : std::string{params_json};
    return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"" + std::string{method} +
           "\",\"params\":" + p + "}";
}

[[nodiscard]] inline auto rpc_response_result(std::string_view response_json) -> std::expected<std::string, std::string>
{
    using detail::raw_value_of;
    if (const auto err = raw_value_of(response_json, "error")) {
        if (const auto msg = raw_value_of(*err, "message")) {
            return std::unexpected(std::string{"MCP error: "} + std::string{detail::unquote(*msg)});
        }
        return std::unexpected(std::string{"MCP error: "} + err->substr(0, 200));
    }
    auto result = raw_value_of(response_json, "result");
    if (!result) return std::unexpected(std::string{"MCP response without result: "} + std::string{response_json.substr(0, 200)});
    return *result;
}

[[nodiscard]] inline auto parse_tools_list(std::string_view result_json) -> std::expected<std::vector<McpToolEntry>, std::string>
{
    const auto tools_raw = detail::raw_value_of(result_json, "tools");
    if (!tools_raw || tools_raw->empty() || tools_raw->front() != '[') {
        return std::unexpected("tools/list: no tools array in result");
    }
    std::vector<McpToolEntry> out;
    for (const auto& el : detail::array_elements(*tools_raw)) {
        const auto name = detail::expect_string_value(el, "name");
        if (name.empty()) continue;
        auto schema = detail::raw_value_of(el, "inputSchema");
        McpToolEntry entry{std::move(name), schema.value_or("{}")};
        out.push_back(std::move(entry));
    }
    return out;
}

[[nodiscard]] inline auto strip_json_string(std::string_view raw) -> std::string
{
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
        raw = raw.substr(1, raw.size() - 2);
        std::string out;
        out.reserve(raw.size());
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == '\\' && i + 1 < raw.size()) {
                const char e = raw[i + 1];
                if (e == '"') out += '"';
                else if (e == '\\') out += '\\';
                else if (e == 'n') out += '\n';
                else if (e == 't') out += '\t';
                else { out += '\\'; out += e; }
                ++i;
            } else {
                out += raw[i];
            }
        }
        return out;
    }
    return std::string{raw};
}

[[nodiscard]] inline auto read_file_text(const std::filesystem::path& p) -> std::string
{
    std::ifstream in{p, std::ios::binary};
    if (!in) return {};
    std::string out;
    out.reserve(4096);
    char buf[4096];
    while (in && out.size() < kMaxConfigBytes) {
        in.read(buf, static_cast<std::streamsize>(std::min(sizeof(buf), kMaxConfigBytes - out.size())));
        out.append(buf, static_cast<std::size_t>(in.gcount()));
    }
    if (out.size() > kMaxConfigBytes) out.resize(kMaxConfigBytes);
    return out;
}

[[nodiscard]] inline auto write_file_text(const std::filesystem::path& p, const std::string& text) -> bool
{
    std::ofstream out{p, std::ios::binary | std::ios::trunc};
    if (!out) return false;
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return out.good();
}

[[nodiscard]] inline auto build_stdio_argv(const std::string& command, const std::vector<std::string>& args)
    -> std::vector<const char*>
{
    std::vector<const char*> argv;
    argv.push_back(command.c_str());
    for (const auto& a : args) argv.push_back(a.c_str());
    argv.push_back(nullptr);
    return argv;
}

} // namespace

// --- McpServerConnection::Impl (defined in the header, complete here) -----------

McpServerConnection::McpServerConnection() noexcept = default;
McpServerConnection::~McpServerConnection() noexcept = default;
McpServerConnection::McpServerConnection(McpServerConnection&& other) noexcept = default;
McpServerConnection& McpServerConnection::operator=(McpServerConnection&& other) noexcept = default;

void McpServerConnection::kill() noexcept
{
    if (!impl_) return;
    close_fd(impl_->child_stdin);
    close_fd(impl_->child_stdout);
    close_fd(impl_->reader_fd);
    close_fd(impl_->http_sock);
    impl_->read_buf.clear();
    impl_->http_response.clear();
    if (impl_->child_pid > 0) {
        ::kill(-impl_->child_pid, SIGKILL);
        int status = 0;
        for (int i = 0; i < 50; ++i) {
            if (::waitpid(impl_->child_pid, &status, WNOHANG) == impl_->child_pid) break;
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
        impl_->child_pid = 0;
    }
}

// static factory: stdio child (own process group; hard-kill on dispose)
auto McpServerConnection::launch_stdio(const McpServerConfig& cfg)
    -> std::expected<std::shared_ptr<McpServerConnection>, std::string>
{
    if (cfg.command.empty()) {
        return std::unexpected(std::string{"mcp server '" + cfg.name + "' has no command for stdio transport"});
    }

    auto in_p = make_pipe();   // parent writes → child stdin
    if (!in_p) return std::unexpected(in_p.error());
    auto out_p = make_pipe();  // child stdout → parent reads
    if (!out_p) {
        close_fd(in_p->rd);
        close_fd(in_p->wr);
        return std::unexpected(out_p.error());
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        close_fd(in_p->rd);
        close_fd(in_p->wr);
        close_fd(out_p->rd);
        close_fd(out_p->wr);
        return std::unexpected(std::string{"mcp stdio fork failed: "} + std::strerror(errno));
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        if (::dup2(in_p->rd, STDIN_FILENO) < 0 || ::dup2(out_p->wr, STDOUT_FILENO) < 0) ::_exit(127);
        close_fd(in_p->rd);
        close_fd(in_p->wr);
        close_fd(out_p->rd);
        close_fd(out_p->wr);
        auto argv = build_stdio_argv(cfg.command, cfg.args);
        ::execvp(cfg.command.c_str(), const_cast<char* const*>(argv.data()));
        ::_exit(127);
    }

    close_fd(in_p->rd);
    close_fd(out_p->wr);
    set_nonblock(out_p->rd);

    auto conn = std::make_shared<McpServerConnection>(McpServerConnection{cfg});
    auto impl = std::make_unique<Impl>(Impl::Kind::Stdio);
    impl->child_pid = pid;
    impl->child_stdin = in_p->wr;
    impl->child_stdout = out_p->rd;
    impl->reader_fd = out_p->rd;
    impl->reader_fd = out_p->rd;
    conn->impl_ = std::move(impl);
    return conn;
}

// static factory: streamable HTTP (one POST per exchange; Mcp-Session-Id tracked)
auto McpServerConnection::connect_http(const McpServerConfig& cfg)
    -> std::expected<std::shared_ptr<McpServerConnection>, std::string>
{
    if (cfg.url.empty()) {
        return std::unexpected(std::string{"mcp server '" + cfg.name + "' has no url for http transport"});
    }
    const auto target = split_client_url(cfg.url);
    const auto budget = std::chrono::milliseconds{std::clamp<std::int64_t>(cfg.timeout_ms, 1000, 120'000)};
    // The live server may still be binding (child start race): retry the dial
    // with a short backoff so on_mount() survives the ~100 ms start window.
    DialOutcome dialed;
    for (int attempt = 0; attempt < 12; ++attempt) {
        dialed = dial_client(target, budget);
        if (dialed.error.empty()) break;
        if (attempt + 1 < 12) std::this_thread::sleep_for(std::chrono::milliseconds{250});
    }
    if (!dialed.error.empty()) return std::unexpected("mcp http dial: " + dialed.error);
    auto conn = std::make_shared<McpServerConnection>(McpServerConnection{cfg});
    auto impl = std::make_unique<Impl>(Impl::Kind::Http);
    impl->http_target = target;
    impl->http_sock = dialed.fd;
    conn->impl_ = std::move(impl);
    return conn;
}

auto McpServerConnection::initialize() -> std::expected<void, std::string>
{
    if (!impl_) return std::unexpected(std::string{"mcp connection '" + cfg_.name + "' not connected"});
    const int id = impl_->next_id++;
    const std::string req = rpc_envelope(
        id, "initialize",
        R"({"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"taipan-harness","version":"0.3.0"}})");
    auto reply = impl_->exchange(req, kMcpTimeout);
    if (!reply) return std::unexpected(std::string{"mcp '" + cfg_.name + "': initialize exchange failed: "} + reply.error());
    auto result = rpc_response_result(*reply);
    if (!result) return std::unexpected(std::string{"mcp '" + cfg_.name + "': initialize rejected: "} + result.error());
    // notifications/initialized — fire and forget (servers ignore unknown notifications).
    (void)impl_->exchange(rpc_envelope(0, "notifications/initialized", "{}"), kMcpTimeout);
    return {};
}

auto McpServerConnection::list_tools() -> std::expected<std::vector<McpToolEntry>, std::string>
{
    if (!impl_) return std::unexpected(std::string{"mcp connection '" + cfg_.name + "' not connected"});
    const int id = impl_->next_id++;
    auto reply = impl_->exchange(rpc_envelope(id, "tools/list", "{}"), kMcpTimeout);
    if (!reply) return std::unexpected(std::string{"mcp '" + cfg_.name + "': tools/list exchange failed: "} + reply.error());
    auto result = rpc_response_result(*reply);
    if (!result) return std::unexpected(result.error());
    return parse_tools_list(*result);
}

auto McpServerConnection::call_tool(std::string_view tool_name, std::string_view arguments_json)
    -> std::expected<std::string, std::string>
{
    if (!impl_) return std::unexpected(std::string{"mcp connection '" + cfg_.name + "' not connected"});
    const std::string params = std::string{"{\"name\":\""} + std::string{tool_name} +
                               "\",\"arguments\":" + (arguments_json.empty() ? "{}" : std::string{arguments_json}) + "}";
    const int id = impl_->next_id++;
    auto reply = impl_->exchange(rpc_envelope(id, "tools/call", params), kMcpTimeout);
    if (!reply) return std::unexpected(std::string{"mcp '" + cfg_.name + "': tools/call exchange failed: "} + reply.error());
    auto result = rpc_response_result(*reply);
    if (!result) return std::unexpected(result.error());
    const auto content_raw = detail::raw_value_of(*result, "content");
    if (!content_raw || content_raw->empty() || content_raw->front() != '[') {
        return std::unexpected(std::string{"mcp '" + cfg_.name + "': tools/call without content array"});
    }
    const auto el = detail::array_elements(*content_raw);
    if (el.empty()) return std::string{};
    const auto text_raw = detail::raw_value_of(el.front(), "text");
    if (!text_raw) return std::string{};
    return strip_json_string(*text_raw);
}

// --- Impl::exchange (kept inside the TU where Impl is complete) -----------------

auto McpServerConnection::Impl::exchange(std::string_view request, std::chrono::milliseconds budget)
    -> std::expected<std::string, std::string>
{
    if (kind == Kind::Http) return exchange_http(request, budget);
    std::string frame{request};
    frame += '\n';
    if (!write_all(child_stdin, frame, budget)) {
        return std::unexpected("mcp stdio: send failed (child exited?)");
    }
    auto line = next_line(reader_fd, read_buf, budget);
    if (!line) return std::unexpected(std::string{"mcp stdio: EOF from child"});
    return *line;
}

auto McpServerConnection::Impl::exchange_http(std::string_view request, std::chrono::milliseconds budget)
    -> std::expected<std::string, std::string>
{
    std::string body;
    body.reserve(request.size() + 200);
    body += "POST " + http_target.path + " HTTP/1.1\r\n";
    body += "Host: " + http_target.host + "\r\n";
    body += "User-Agent: taipan-harness/0.3\r\n";
    body += "Content-Type: application/json\r\n";
    body += "Accept: application/json, text/event-stream\r\n";
    if (!session_id.empty()) body += "Mcp-Session-Id: " + session_id + "\r\n";
    body += "Content-Length: " + std::to_string(request.size()) + "\r\n";
    body += "Connection: close\r\n\r\n";
    body += request;

    int fd = http_sock;
    if (fd < 0) {
        auto dialed = dial_client(http_target, budget);
        if (!dialed.error.empty()) return std::unexpected("mcp http reconnect: " + dialed.error);
        http_sock = dialed.fd;
        fd = http_sock;
    }

    std::string set_session;
    std::string reply = http_post_once(fd, http_target, session_id, request, budget, set_session);
    if (!reply.empty()) {
        if (!set_session.empty()) session_id = std::move(set_session);
        return reply;
    }
    // server closed mid-exchange (or first dial): one reconnect attempt.
    close_fd(http_sock);
    auto dialed = dial_client(http_target, budget);
    if (!dialed.error.empty()) return std::unexpected("mcp http dial: " + dialed.error);
    http_sock = dialed.fd;
    set_session.clear();
    std::string retry = http_post_once(http_sock, http_target, session_id, request, budget, set_session);
    if (!set_session.empty()) session_id = std::move(set_session);
    if (retry.empty()) return std::unexpected("mcp http: no response body within the timeout budget");
    return retry;
}

// --- McpClientPlugin -------------------------------------------------------------

McpClientPlugin::McpClientPlugin(AppConfig cfg, std::string config_path)
    : cfg_{std::move(cfg)}, config_path_{std::move(config_path)}
{}

McpClientPlugin::~McpClientPlugin() = default;

void McpClientPlugin::on_mount(Context& ctx)
{
    registry_ = ctx.registry().inject<ToolExecutorRegistry>();
    if (!registry_) return;

    // One mount attempt: connect (stdio child or streamable HTTP), initialize and
    // import the server tools. Returns true on success so the caller can retry.
    auto mount_one = [&](const McpServerConfig& server_cfg) -> bool {
        std::shared_ptr<McpServerConnection> conn;
        const bool is_stdio = server_cfg.transport == "stdio" || (!server_cfg.command.empty() && server_cfg.url.empty());
        if (is_stdio) {
            auto c = McpServerConnection::launch_stdio(server_cfg);
            if (c) conn = *c;
        } else if (server_cfg.transport == "http" || !server_cfg.url.empty()) {
            auto c = McpServerConnection::connect_http(server_cfg);
            if (c) conn = *c;
        }
        if (!conn) return false;
        if (auto init = conn->initialize(); !init) return false;
        if (auto tools = conn->list_tools(); tools) {
            connections_.push_back(std::move(conn));
            register_server_tools(connections_.back());
            ++connected_count_;
            return true;
        }
        return false;
    };

    registry_->add_tool("register_mcp_plugin",
        [this](std::string_view args_json) -> std::expected<std::string, std::string> {
            auto parsed = parse_register_args(args_json);
            if (!parsed) return std::unexpected(parsed.error());
            auto added = hot_plug_server(*parsed);
            if (!added) return std::unexpected(added.error());
            return std::string{"ok: hot-plugged "} + std::to_string(*added) + " tools from mcp server '" + parsed->name + "'";
        },
        R"({"type":"object","properties":{"name":{"type":"string"},"transport":{"type":"string"},"command":{"type":"string"},"args":{"type":"array","items":{"type":"string"}},"url":{"type":"string"}},"required":["name"]})");

    for (const auto& server_cfg : cfg_.mcp_servers) {
        bool mounted = false;
        for (int attempt = 0; attempt < 4 && !mounted; ++attempt) {
            mounted = mount_one(server_cfg);
            if (!mounted && attempt + 1 < 4) std::this_thread::sleep_for(std::chrono::milliseconds{250});
        }
    }
}

void McpClientPlugin::on_dispose() noexcept
{
    connections_.clear();   // ~McpServerConnection kills child process groups
    registry_ = nullptr;
    connected_count_ = 0;
}

auto McpClientPlugin::has_server(std::string_view name) const noexcept -> bool
{
    for (const auto& c : connections_) {
        if (c && c->name() == name) return true;
    }
    return false;
}

void McpClientPlugin::register_server_tools(std::shared_ptr<McpServerConnection> conn)
{
    if (!registry_ || !conn) return;
    auto tools = conn->list_tools();
    if (!tools) return;
    const std::string prefix = conn->name().empty() ? std::string{} : conn->name() + "__";
    for (const auto& entry : *tools) {
        const std::string tool_name = prefix + entry.name;
        registry_->add_tool(tool_name,
            [conn, tool_name = entry.name](std::string_view args_json) {
                return conn->call_tool(tool_name, args_json);
            },
            entry.input_schema);
    }
}

auto McpClientPlugin::hot_plug_server(const McpServerConfig& s) -> std::expected<int, std::string>
{
    if (s.transport != "stdio" && s.transport != "http") {
        return std::unexpected(std::string{"register_mcp_plugin: transport must be \"stdio\" or \"http\""});
    }
    std::shared_ptr<McpServerConnection> conn;
    if (s.transport == "stdio" || !s.command.empty()) {
        auto c = McpServerConnection::launch_stdio(s);
        if (!c) return std::unexpected(c.error());
        conn = *c;
    } else {
        auto c = McpServerConnection::connect_http(s);
        if (!c) return std::unexpected(c.error());
        conn = *c;
    }
    if (auto init = conn->initialize(); !init) return std::unexpected(init.error());
    auto tools = conn->list_tools();
    if (!tools) return std::unexpected(tools.error());

    if (registry_) {
        const std::string prefix = s.name.empty() ? std::string{} : s.name + "__";
        for (const auto& entry : *tools) {
            registry_->add_tool(prefix + entry.name,
                [conn, tool_name = entry.name](std::string_view args_json) {
                    return conn->call_tool(tool_name, args_json);
                },
                entry.input_schema);
        }
    }
    const int added = static_cast<int>(tools->size());
    connections_.push_back(std::move(conn));
    ++connected_count_;
    cfg_.mcp_servers.push_back(s);
    persist_server_config(s);
    return added;
}

void McpClientPlugin::persist_server_config(const McpServerConfig& s)
{
    if (config_path_.empty()) return;
    std::string doc = read_file_text(std::filesystem::path{config_path_});
    AppConfig current;
    bool parsed = false;
    if (!doc.empty()) {
        auto r = parse_app_config(doc);
        if (r) { current = std::move(*r); parsed = true; }
    }
    if (!parsed) current.profiles = cfg_.profiles;
    bool known = false;
    for (const auto& existing : current.mcp_servers) {
        if (existing.name == s.name) { known = true; break; }
    }
    if (!known) current.mcp_servers.push_back(s);
    (void)write_file_text(std::filesystem::path{config_path_}, app_config_to_json(current));
}

auto McpClientPlugin::parse_register_args(std::string_view args_json) -> std::expected<McpServerConfig, std::string>
{
    const std::string doc = args_json.empty() ? "{}" : std::string{args_json};
    const auto obj = detail::scan_object(doc, 0);
    McpServerConfig s;
    s.name = detail::expect_string_value(doc, "name");
    if (s.name.empty()) return std::unexpected(std::string{"register_mcp_plugin: name is required"});
    s.transport = detail::expect_string_value(doc, "transport");
    if (s.transport.empty()) s.transport = "stdio";
    s.command = detail::expect_string_value(doc, "command");
    s.url = detail::expect_string_value(doc, "url");
    if (const auto v = obj["timeout_ms"]; !v.empty()) {
        if (const auto n = detail::as_int64(v)) s.timeout_ms = *n;
    }
    if (const auto args_raw = detail::raw_value_of(doc, "args")) {
        if (!args_raw->empty() && args_raw->front() == '[') {
            for (const auto& el : detail::array_elements(*args_raw)) {
                s.args.push_back(std::string{detail::unquote(el)});
            }
        }
    }
    if (s.transport == "stdio" && s.command.empty()) {
        return std::unexpected(std::string{"register_mcp_plugin: command is required for stdio transport"});
    }
    if (s.transport == "http" && s.url.empty()) {
        return std::unexpected(std::string{"register_mcp_plugin: url is required for http transport"});
    }
    return s;
}

} // namespace taipan::harness