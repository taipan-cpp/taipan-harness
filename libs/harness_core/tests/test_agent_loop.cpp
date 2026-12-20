// SPDX-License-Identifier: MIT
// libs/harness_core/tests/test_agent_loop.cpp — Wave 4.2c agent-loop tests.
//
// Covers (per the Wave 4.2c plan):
//   1. successful AgentLoop cycle with write_file / read_file tool calls
//      against a live taipan::http1::Http1Server mock (port 0, SSE body);
//   2. 3 identical tool errors in a row -> WatchdogPlugin fires (threshold 3)
//      -> escalation to a live mock `architect` server -> the worker loop
//      finishes successfully after the architect hint;
//   3. WaveQueue in a throwaway git repo: wave 1 commits, wave 2 writes an
//      untracked file then gets stuck with NO architect configured -> the
//      queue rolls back to wave 1's commit (reset --hard + clean -fd) and
//      stops; wave 1's file survives, wave 2's file is gone;
//   4. malformed_json from the Fail-Fast SSE parser: the tool is NEVER
//      called, the diagnostics go straight back to the model, and the loop
//      finishes on the next (clean) reply.
//
// Reflection-free TU: the tool argument structs are parsed inside
// src/builtin_tools.cpp (the single -freflection rung). This test pulls
// taipan::http1 (the mock transport) exactly like test_llm_client.cpp.

#include "taipan/harness/agent_loop.hpp"
#include "taipan/harness/builtin_tools.hpp"
#include "taipan/harness/context.hpp"
#include "taipan/harness/git_utils.hpp"
#include "taipan/harness/wave_queue.hpp"
#include "taipan/harness/watchdog_plugin.hpp"
#include "taipan/http1/server.hpp"
#include "taipan/llm/llm_client.hpp"
#include "taipan/llm/provider_config.hpp"
#include "taipan/web/ports.hpp"
#include "taipan/watchdog/watchdog.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <spawn.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

extern char** environ;

#include <gtest/gtest.h>

using namespace taipan::harness;
namespace fs = std::filesystem;
using taipan::llm::ChatMessage;
using taipan::llm::HarnessConfig;
using taipan::llm::LlmResult;
using taipan::llm::ProviderProfile;

namespace web = taipan::core;

// --- fixtures: raw POSIX socket helpers (mirrors test_llm_client.cpp) ----------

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

// --- scripted SSE mock: POST /v1/chat/completions returns bodies[N] ----------
// `bodies` are raw SSE payloads (the router answers 200 text/event-stream).
// The mock counts every POST and answers with bodies[min(idx, last)]: a
// scripted multi-turn conversation without any real model. The shared struct
// lives in a shared_ptr so the middleware closure keeps it alive.

// Raw per-connection TCP mock: captures each request body verbatim into
// `captured` (OpenAI tools / tool_choice / tool_call_id assertions over the
// wire) and replies bodies[N] as SSE per connection. The worker accepts
// exactly bodies.size() connections and then exits; the returned thread is
// joined by the test (ASan-clean: no detached threads, no fd leaks).

struct RawScripted {
    std::uint16_t port{0};
    std::thread worker;
};

[[nodiscard]] static auto make_raw_scripted_server(const std::vector<std::string>& bodies,
                                                   std::vector<std::string>& captured) -> RawScripted
{
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) throw std::runtime_error("raw scripted mock: socket() failed");
    const int on = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    if (::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(listen_fd);
        throw std::runtime_error("raw scripted mock: bind() failed");
    }
    socklen_t addr_len = sizeof(addr);
    ::getsockname(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), &addr_len);
    const std::uint16_t port = ::ntohs(addr.sin_port);
    if (::listen(listen_fd, 8) < 0) {
        ::close(listen_fd);
        throw std::runtime_error("raw scripted mock: listen() failed");
    }

    captured.resize(bodies.size());
    RawScripted rs;
    rs.port = port;
    rs.worker = std::thread{[listen_fd, &bodies, &captured] {
        struct ListenGuard { int fd; ~ListenGuard() noexcept { ::close(fd); } } lg{listen_fd};
        struct timeval tv {};
        tv.tv_sec = 2; tv.tv_usec = 0;
        std::size_t remaining = bodies.size();
        while (remaining > 0) {
            struct sockaddr_in c {};
            socklen_t clen = sizeof(c);
            const int cfd = ::accept4(listen_fd, reinterpret_cast<struct sockaddr*>(&c), &clen, SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                break;
            }
            const int idx = static_cast<int>(bodies.size() - remaining);
            --remaining;
            std::thread{[cfd, idx, &bodies, &captured] {
                struct ConnGuard { int fd; ~ConnGuard() noexcept { ::close(fd); } } cg{cfd};
                char buf[4096];
                std::string req;
                struct timeval rtv {};
                rtv.tv_sec = 2; rtv.tv_usec = 0;
                ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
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
                    if (idx < static_cast<int>(captured.size()) && body_start + cl <= req.size())
                        captured[idx] = req.substr(body_start, cl);
                }
                const std::string& sse = bodies[std::min(static_cast<std::size_t>(idx), bodies.size() - 1)];
                std::string head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\n"
                                   "Connection: close\r\nContent-Length: " + std::to_string(sse.size()) + "\r\n\r\n";
                const std::string resp = head + sse;
                for (int sent = 0; sent < static_cast<int>(resp.size()); ) {
                    const int r = ::send(cfd, resp.data() + sent, static_cast<int>(resp.size()) - sent, MSG_NOSIGNAL);
                    if (r <= 0) break;
                    sent += r;
                }
            }}.detach();
        }
    }};
    return rs;
}

struct ScriptedMock {
    std::vector<std::string> bodies;
    std::atomic<int> calls{0};
};

struct MockServer {
    web::Router router;
    std::unique_ptr<taipan::http1::Http1Server> server;
    std::uint16_t port{0};
};

[[nodiscard]] static auto make_scripted_server(std::shared_ptr<ScriptedMock> script) -> MockServer
{
    MockServer ms;
    ms.router.use([script](web::RequestHead& head, web::ByteStream&, web::AbortSignal&, web::Router::NextFn& next)
                  -> web::RawResponse {
        if (head.method == web::HttpMethod::Post && head.path == "/v1/chat/completions") {
            const int idx = script->calls.fetch_add(1, std::memory_order_relaxed);
            const int last = static_cast<int>(script->bodies.size()) - 1;
            const std::string& body = script->bodies[std::min(idx, last)];
            return web::RawResponse{200, {{"Content-Type", "text/event-stream"}}, body};
        }
        return next();
    });
    ms.server = std::make_unique<taipan::http1::Http1Server>(ms.router);
    ms.server->start(0);
    ms.port = ms.server->bound_port();
    return ms;
}

// --- SSE body builders ---------------------------------------------------------

[[nodiscard]] static auto worker_tool_call(std::string_view name, std::string_view arguments_json) -> std::string
{
    // One `data:` payload carrying a single tool_call delta + the [DONE] line.
    std::string body = "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"";
    body += name;
    body += "\",\"arguments\":\"";
    // arguments_json is JSON text; escape quotes for the JSON string value.
    for (char c : arguments_json) {
        if (c == '"') body += "\\\"";
        else if (c == '\\') body += "\\\\";
        else body += c;
    }
    body += "\"}}]}}]}\n";
    body += "data: [DONE]\n";
    return body;
}

[[nodiscard]] static auto worker_content(std::string_view text) -> std::string
{
    std::string body = "data: {\"choices\":[{\"delta\":{\"content\":\"";
    for (char c : text) {
        if (c == '"') body += "\\\"";
        else if (c == '\\') body += "\\\\";
        else if (c == '\n') body += "\\n";
        else body += c;
    }
    body += "\"}}]}\n";
    body += "data: [DONE]\n";
    return body;
}

[[nodiscard]] static auto worker_profile(std::uint16_t port) -> ProviderProfile
{
    ProviderProfile p;
    p.name = "worker";
    p.base_url = "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
    p.model = "mock-1";
    p.timeout_ms = 5000;
    p.temperature = 0;
    p.max_tokens = 64;
    return p;
}

[[nodiscard]] static auto architect_profile(std::uint16_t port) -> ProviderProfile
{
    auto p = worker_profile(port);
    p.name = "architect";
    return p;
}

// --- git helpers (mirrors test_watchdog.cpp; the tests own the POSIX surface) --

// Split a shell-style command line into argv words (whitespace-separated;
// quotes are honoured so values with spaces ride as ONE argv element and no
// /bin/sh ever sees the command). `git -C repo <words...>` stays argv-safe.
[[nodiscard]] static auto split_argv(std::string_view cmd) -> std::vector<std::string>
{
    std::vector<std::string> out;
    std::string cur;
    bool quoted = false;
    char quote = 0;
    for (char c : cmd) {
        if (c == ' ' && !quoted) {
            if (!cur.empty()) { out.push_back(std::move(cur)); cur.clear(); }
        } else if ((c == '"' || c == '\'') && !quoted) {
            quoted = true; quote = c;
        } else if (quoted && c == quote) {
            quoted = false;
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

// Declaration first: git_capture/git_status call git_run before its definition.
[[nodiscard]] static auto git_run(const fs::path& repo, const std::vector<std::string>& args, bool capture)
    -> std::pair<int, std::string>;

[[nodiscard]] static auto git_capture(const fs::path& repo, std::string_view args) -> std::pair<int, std::string>
{
    return git_run(repo, split_argv(args), true);
}

[[nodiscard]] static auto git_status(const fs::path& repo, std::string_view args) -> int
{
    return git_run(repo, split_argv(args), false).first;
}

// Vector overload: callers that need a value (e.g. a commit message) to ride as
// its own argv element pass the words directly.
[[nodiscard]] static auto git_status(const fs::path& repo, const std::vector<std::string>& args) -> int
{
    return git_run(repo, args, false).first;
}

[[nodiscard]] static auto git_capture(const fs::path& repo, const std::vector<std::string>& args) -> std::pair<int, std::string>
{
    return git_run(repo, args, true);
}

// Run `git -C repo argv...` via fork+execvp (no shell): repo paths with spaces
// and metacharacters ($(), quotes) in values like commit messages are safe.
[[nodiscard]] static auto git_run(const fs::path& repo, const std::vector<std::string>& args, bool capture)
    -> std::pair<int, std::string>
{
    if (repo.empty()) return {127, {}};
    std::vector<char*> argv;
    argv.reserve(4 + args.size());
    argv.push_back(const_cast<char*>("git"));
    argv.push_back(const_cast<char*>("-C"));
    argv.push_back(const_cast<char*>(repo.c_str()));
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    int pipefd[2] = {-1, -1};
    if (capture) {
        if (::pipe(pipefd) != 0) return {127, {}};
    }
    posix_spawn_file_actions_t actions{};
    if (::posix_spawn_file_actions_init(&actions) != 0) {
        if (capture) { ::close(pipefd[0]); ::close(pipefd[1]); }
        return {127, {}};
    }
    struct ActionsGuard {
        posix_spawn_file_actions_t* p;
        ~ActionsGuard() noexcept { ::posix_spawn_file_actions_destroy(p); }
    } ag{&actions};
    if (capture) {
        if (::posix_spawn_file_actions_addclose(&actions, pipefd[0]) != 0 ||
            ::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO) != 0 ||
            ::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO) != 0 ||
            ::posix_spawn_file_actions_addclose(&actions, pipefd[1]) != 0) {
            ::close(pipefd[0]); ::close(pipefd[1]); return {127, {}};
        }
    } else {
        if (::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) != 0 ||
            ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) != 0) {
            return {127, {}};
        }
    }

    pid_t pid = -1;
    if (::posix_spawn(&pid, "/usr/bin/git", &actions, nullptr, argv.data(), environ) != 0) {
        if (capture) { ::close(pipefd[0]); ::close(pipefd[1]); }
        return {127, {}};
    }
    if (capture) ::close(pipefd[1]);

    std::string out;
    if (capture) {
        std::array<char, 256> buf{};
        for (;;) {
            const auto n = ::read(pipefd[0], buf.data(), buf.size());
            if (n > 0) out.append(buf.data(), static_cast<std::size_t>(n));
            else if (n == 0) break;
            else if (errno != EINTR) break;
        }
        ::close(pipefd[0]);
    }

    int st = 0;
    if (::waitpid(pid, &st, 0) < 0) return {127, {}};
    return {(WIFEXITED(st)) ? WEXITSTATUS(st) : 127, out};
}

[[nodiscard]] static auto make_temp_repo() -> fs::path
{
    const fs::path repo = fs::temp_directory_path() / ("taipan_wave42c_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(repo, ec);
    fs::create_directories(repo, ec);
    if (git_status(repo, "init -q") != 0) throw std::runtime_error("git init failed");
    if (git_status(repo, "config user.name test") != 0) throw std::runtime_error("git config user.name failed");
    if (git_status(repo, "config user.email test@example.com") != 0) throw std::runtime_error("git config user.email failed");
    return repo;
}

static void write_file(const fs::path& repo, std::string_view name, std::string_view content)
{
    std::ofstream{repo / name} << content;
}

[[nodiscard]] static auto read_file(const fs::path& repo, std::string_view name) -> std::string
{
    std::ifstream in{repo / name, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>{in}, {}};
}

static void commit_all(const fs::path& repo, std::string_view message)
{
    if (git_status(repo, "add -A") != 0) throw std::runtime_error("git add failed");
    if (git_status(repo, {"commit", "-q", "-m", std::string{message}}) != 0) throw std::runtime_error("git commit failed");
}

// --- harness builder (fresh microkernel per wave: watchdog counters reset) -----

[[nodiscard]] static auto mount_harness(const fs::path& repo_dir,
                                        std::function<void(ToolExecutorRegistry&)> add_extra_tools = {})
    -> std::pair<std::unique_ptr<Context>, ToolExecutorRegistry*>
{
    auto tools = std::make_unique<BuiltinToolsPlugin>(repo_dir.string());
    ToolExecutorRegistry* reg = &tools->registry();
    if (add_extra_tools) add_extra_tools(*reg);
    auto ctx = std::make_unique<Context>();
    ctx->install(std::move(tools));
    ctx->install(std::make_unique<WatchdogPlugin>(repo_dir.string()));
    return {std::move(ctx), reg};
}

// --- 1. successful cycle: write_file then read_file ----------------------------

TEST(AgentLoop, SuccessfulCycleWithWriteFileAndReadFile)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_agent_ok_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("write_file", R"({"path":"notes.txt","content":"hello wave 1"})"),
        worker_tool_call("read_file", R"({"path":"notes.txt"})"),
        worker_content("wave 1 done"),
    };
    auto mock = make_scripted_server(script);
    ASSERT_NE(mock.port, 0);

    auto [ctx, reg] = mount_harness(tmp);
    HarnessConfig profiles;
    profiles.worker = worker_profile(mock.port);

    AgentLoop loop{*ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("write notes.txt then read it back", "unused-checkpoint");
    ctx->dispose();

    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->find("wave 1 done"), std::string::npos);
    EXPECT_EQ(read_file(tmp, "notes.txt"), "hello wave 1");

    mock.server->stop(); mock.server->join();
    fs::remove_all(tmp, ec);
}

// --- 13. git argv execution: commit messages with shell metacharacters ride ---
// as a single argv element (external review finding #2). The message carries
// $(), single quotes, double quotes, backticks and spaces — the exact payload
// that broke `git commit -q -m <message>` through /bin/sh. With execvp there
// is no shell, so the commit must succeed verbatim and `git log --oneline`
// must show the whole message. Also exercises a repo path WITH A SPACE for
// `git -C <repo_dir>` argv riding.

TEST(GitUtils, CommitAllWithSpecialCharsRidesAsArgvAndRepoPathWithSpaces)
{
    const fs::path repo = make_temp_repo();
    // A repo directory whose path contains a space (WaveQueue --repo paths).
    const fs::path spaced = fs::temp_directory_path() / ("taipan_git_execvp_test_" + std::to_string(::getpid()) + " dir");
    std::error_code ec;
    fs::remove_all(spaced, ec);
    fs::create_directories(spaced, ec);
    if (git_status(spaced, "init -q") != 0) throw std::runtime_error("git init failed");
    ASSERT_EQ(git_status(spaced, "config user.name test"), 0);
    ASSERT_EQ(git_status(spaced, "config user.email test@example.com"), 0);
    write_file(spaced, "f.txt", "v1");

    const std::string message = "wave $() 'single' \"double\" back`tick and spaces";
    ASSERT_TRUE(git::commit_all(spaced.string(), message)) << "commit_all must survive metacharacters";

    auto [log_code, log_out] = git_capture(spaced, "log --oneline -1");
    (void)log_code;
    EXPECT_NE(log_out.find(message), std::string::npos) << "git log: " << log_out;

    // diff_text on the clean tree is empty; the commit did not leak shell noise.
    EXPECT_TRUE(git::diff_text(spaced.string()).empty());

    fs::remove_all(spaced, ec);
}

// --- 2. 3 identical errors -> WatchdogPlugin -> architect escalation -----------

TEST(AgentLoop, WatchdogEscalatesToArchitectThenSucceeds)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_agent_arch_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    auto worker_script = std::make_shared<ScriptedMock>();
    worker_script->bodies = {
        worker_tool_call("fail_tool", "{}"),
        worker_tool_call("fail_tool", "{}"),
        worker_tool_call("fail_tool", "{}"),
        worker_content("recovered after architect hint"),
    };
    auto worker_mock = make_scripted_server(worker_script);
    ASSERT_NE(worker_mock.port, 0);

    auto architect_script = std::make_shared<ScriptedMock>();
    architect_script->bodies = {worker_content("ARCHITECT HINT: retry the failing step once more")};
    auto architect_mock = make_scripted_server(architect_script);
    ASSERT_NE(architect_mock.port, 0);

    auto [ctx, reg] = mount_harness(tmp, [](ToolExecutorRegistry& r) {
        r.add_tool("fail_tool", [](std::string_view /*args_json*/) { return std::unexpected(std::string{"boom"}); },
                   R"({"type":"object"})");
    });
    HarnessConfig profiles;
    profiles.worker = worker_profile(worker_mock.port);
    profiles.architect = architect_profile(architect_mock.port);

    AgentLoop loop{*ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("fail three times then recover", "unused-checkpoint");
    ctx->dispose();

    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->find("recovered after architect hint"), std::string::npos);
    EXPECT_EQ(worker_script->calls.load(), 4);   // 3 failing turns + 1 recovering turn
    EXPECT_EQ(architect_script->calls.load(), 1); // exactly one escalation

    worker_mock.server->stop(); worker_mock.server->join();
    architect_mock.server->stop(); architect_mock.server->join();
    fs::remove_all(tmp, ec);
}

// --- 3. WaveQueue: wave 1 commits, wave 2 stuck (no architect) -> rollback -----

TEST(WaveQueue, StuckWaveRollsBackToWaveOneCommit)
{
    const fs::path repo = make_temp_repo();
    write_file(repo, "seed.txt", "seed");
    commit_all(repo, "seed");

    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("write_file", R"({"path":"wave1.txt","content":"committed-v1"})"), // idx0 wave1 turn1
        worker_content("wave 1 done"),                                                        // idx1 wave1 turn2
        worker_tool_call("write_file", R"({"path":"wave2.txt","content":"uncommitted-v2"})"), // idx2 wave2 turn1
        worker_tool_call("fail_tool", "{}"),                                                  // idx3 wave2 turn2 (boom #1)
        worker_tool_call("fail_tool", "{}"),                                                  // idx4 wave2 boom #2
        worker_tool_call("fail_tool", "{}"),                                                  // idx5 wave2 boom #3 -> abort
        worker_content("never reached"),
    };
    auto mock = make_scripted_server(script);
    ASSERT_NE(mock.port, 0);

    auto [ctx_holder, reg] = mount_harness(repo, [](ToolExecutorRegistry& r) {
        r.add_tool("fail_tool", [](std::string_view /*args_json*/) { return std::unexpected(std::string{"boom"}); },
                   R"({"type":"object"})");
    });
    // The WaveQueue builds its own per-wave contexts; `reg` is borrowed here.
    (void)ctx_holder;

    WaveQueue queue{repo.string(), {{"commit wave 1 file"}, {"write wave2 then get stuck"}}};
    HarnessConfig profiles;
    profiles.worker = worker_profile(mock.port);

    auto result = queue.run(profiles, *reg, 8);
    EXPECT_FALSE(result);
    ASSERT_TRUE(result.has_value() == false);
    EXPECT_NE(result.error().find("watchdog abort"), std::string::npos)
        << "abort report: " << result.error();

    // wave 1's file survived (committed before wave 2's checkpoint)...
    EXPECT_EQ(read_file(repo, "wave1.txt"), "committed-v1");
    // ...wave 2's untracked file was removed by `git clean -fd` on rollback.
    EXPECT_FALSE(fs::exists(repo / "wave2.txt"));

    auto [log_code, log_out] = git_capture(repo, "log --oneline");
    (void)log_code;
    EXPECT_NE(log_out.find("wave(1):"), std::string::npos) << "git log: " << log_out;

    mock.server->stop(); mock.server->join();
}

// --- 4. malformed_json: diagnostics to the model, tool never called ------------

TEST(AgentLoop, MalformedJsonReturnsDiagnosticsWithoutCallingTool)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_agent_malformed_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    auto script = std::make_shared<ScriptedMock>();
    // arguments_json is UNBALANCED JSON: the SSE parser must flag malformed.
    script->bodies = {
        worker_tool_call("write_file", R"({"path":"malformed.txt","content":"x")"),
        worker_content("ok after fix"),
    };
    auto mock = make_scripted_server(script);
    ASSERT_NE(mock.port, 0);

    auto [ctx, reg] = mount_harness(tmp);
    HarnessConfig profiles;
    profiles.worker = worker_profile(mock.port);

    AgentLoop loop{*ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("a malformed tool call must never reach the tool", "unused-checkpoint");
    ctx->dispose();

    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->find("ok after fix"), std::string::npos);
    EXPECT_FALSE(fs::exists(tmp / "malformed.txt")) << "the malformed write_file call must never execute";

    mock.server->stop(); mock.server->join();
    fs::remove_all(tmp, ec);
}
// --- 5. OpenAI tools array + tool_choice:auto + tool_call_id on the wire -----

TEST(AgentLoop, PostStreamSendsToolsArrayToolChoiceAndToolCallId)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_agent_tools_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // Turn 1: worker emits a tool_call (id fixed to "call_1" by the SSE
    // builder); turn 2: worker answers the tool result with plain content.
    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("echo_tool", "{}"),
        worker_content("wave done"),
    };
    std::vector<std::string> captured(script->bodies.size());
    auto rs = make_raw_scripted_server(script->bodies, captured);
    ASSERT_NE(rs.port, 0);

    auto [ctx, reg] = mount_harness(tmp, [](ToolExecutorRegistry& r) {
        r.add_tool("echo_tool", [](std::string_view /*args_json*/) -> std::expected<std::string, std::string> {
            return std::string{"echo: ok"};
        }, R"({"type":"object"})", "echoes its input back");
        // Tool registered WITHOUT a description: tools_json() must fall back to
        // the tool name so the "description" field is never empty (HTTP 422).
        r.add_tool("no_desc_tool", [](std::string_view /*args_json*/) -> std::expected<std::string, std::string> {
            return std::string{"x"};
        }, R"({"type":"object"})");
    });
    HarnessConfig profiles;
    profiles.worker = worker_profile(rs.port);

    AgentLoop loop{*ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("call echo_tool once then report", "unused-checkpoint");
    ctx->dispose();
    if (rs.worker.joinable()) rs.worker.join();

    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->find("wave done"), std::string::npos);
    ASSERT_GE(captured.size(), 2u) << "expected two POST bodies (turn 1 + turn 2)";

    // Both POSTs must carry the OpenAI Function Calling envelope.
    for (std::size_t i = 0; i < 2; ++i) {
        EXPECT_NE(captured[i].find("\"tools\":["), std::string::npos) << "turn " << i << " body: " << captured[i];
        EXPECT_NE(captured[i].find("\"tool_choice\":\"auto\""), std::string::npos) << "turn " << i << " body: " << captured[i];
        EXPECT_NE(captured[i].find("\"name\":\"echo_tool\""), std::string::npos) << "turn " << i << " body: " << captured[i];
        EXPECT_NE(captured[i].find("\"description\":\"echoes its input back\""), std::string::npos)
            << "turn " << i << " body: " << captured[i];
        // GigaChat / Cloud.ru 422 compat, enforced in the transport regardless
        // of the profile's stream flag (the mock profile defaults stream:true):
        // a non-empty tools array forces stream:false + a fractional-part
        // temperature literal, the Accept header switches to application/json,
        // and the wire body never carries a "system" role (the instruction
        // context rides as the leading user message).
        EXPECT_NE(captured[i].find("\"stream\":false"), std::string::npos) << "turn " << i << " body: " << captured[i];
        EXPECT_EQ(captured[i].find("\"stream\":true"), std::string::npos) << "turn " << i << " body: " << captured[i];
        EXPECT_NE(captured[i].find("\"temperature\":0.0"), std::string::npos) << "turn " << i << " body: " << captured[i];
        EXPECT_EQ(captured[i].find("\"role\":\"system\""), std::string::npos) << "turn " << i << " body: " << captured[i];
    }
    // Turn 2's messages array must carry the tool result with tool_call_id.
    EXPECT_NE(captured[1].find("\"role\":\"tool\""), std::string::npos) << captured[1];
    EXPECT_NE(captured[1].find("\"tool_call_id\":\"call_1\""), std::string::npos) << captured[1];
    // GigaChat / Cloud.ru 422 compliance: the tool result content must be a
    // JSON object {"result":"echo: ok"} (a string value that parses as JSON),
    // not a bare string.
    EXPECT_NE(captured[1].find(R"("content":"{\"result\":\"echo: ok\"}")"), std::string::npos) << captured[1];
    // The tools array must carry a non-empty "description" for every tool:
    // no_desc_tool has no description, so tools_json() substitutes its name.
    EXPECT_NE(captured[0].find(R"("description":"no_desc_tool")"), std::string::npos) << captured[0];

    // Turn 2's messages array must also carry the assistant message with the
    // tool_calls array even though its content is empty (the first turn's
    // worker reply carried only a tool_call, no content): without it cloud
    // providers (GigaChat / Cloud.ru) answer "converting tool message: function
    // not found" on the second step. OpenAI / GigaChat converters reject 422
    // the `"content":""` + `"tool_calls"` combination, so the empty text
    // serializes as JSON null (RFC chat-completions shape).
    EXPECT_NE(captured[1].find("\"role\":\"assistant\""), std::string::npos) << captured[1];
    EXPECT_NE(captured[1].find("\"content\":null"), std::string::npos) << captured[1];
    EXPECT_EQ(captured[1].find("\"content\":\"\""), std::string::npos) << captured[1];
    EXPECT_NE(captured[1].find("\"tool_calls\":["), std::string::npos) << captured[1];
    EXPECT_NE(captured[1].find("\"name\":\"echo_tool\""), std::string::npos) << captured[1];
    // The tool result message must carry both tool_call_id and the function name.
    EXPECT_NE(captured[1].find("\"tool_call_id\":\"call_1\",\"name\":\"echo_tool\""), std::string::npos) << captured[1];

    fs::remove_all(tmp, ec);
}

// --- 6. tool error content is wrapped in a {"error":"..."} JSON object ---------

TEST(AgentLoop, ToolErrorContentIsJsonObject)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_agent_toolerr_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("fail_tool", "{}"),
        worker_content("recovered"),
    };
    std::vector<std::string> captured(script->bodies.size());
    auto rs = make_raw_scripted_server(script->bodies, captured);
    ASSERT_NE(rs.port, 0);

    auto [ctx, reg] = mount_harness(tmp, [](ToolExecutorRegistry& r) {
        r.add_tool("fail_tool", [](std::string_view /*args_json*/) { return std::unexpected(std::string{"boom"}); },
                   R"({"type":"object"})");
    });
    HarnessConfig profiles;
    profiles.worker = worker_profile(rs.port);

    AgentLoop loop{*ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("fail once then recover", "unused-checkpoint");
    ctx->dispose();
    if (rs.worker.joinable()) rs.worker.join();

    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->find("recovered"), std::string::npos);
    ASSERT_GE(captured.size(), 2u);
    // The tool message must carry {"error":"boom"} as its content object.
    EXPECT_NE(captured[1].find(R"("role":"tool")"), std::string::npos) << captured[1];
    EXPECT_NE(captured[1].find(R"("content":"{\"error\":\"boom\"}")"), std::string::npos) << captured[1];

    fs::remove_all(tmp, ec);
}

// --- 7. outgoing wire body is 100% valid JSON (strict parse + taipan codec) ----
#include <coroutine>

[[nodiscard]] static auto json_body_source(std::string text) -> taipan::codec::Generator<std::span<const char>>
{
    if (!text.empty()) co_yield std::span<const char>{text.data(), text.size()};
}

struct StrictJsonValidator {
    std::string_view s;
    std::size_t pos{0};
    std::size_t error_pos{std::string_view::npos};

    [[nodiscard]] auto valid() -> bool
    {
        skip_ws();
        if (pos >= s.size()) { error_pos = 0; return false; }
        if (!parse_value()) return false;
        skip_ws();
        if (pos != s.size()) { error_pos = pos; return false; }
        return true;
    }

  private:
    void skip_ws()
    {
        while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) ++pos;
    }
    [[nodiscard]] bool parse_string()
    {
        ++pos; // opening quote
        while (pos < s.size()) {
            const char c = s[pos];
            if (c == '"') { ++pos; return true; }
            if (c == '\\') {
                ++pos;
                if (pos >= s.size()) { error_pos = pos; return false; }
                const char e = s[pos];
                if (e == 'u') {
                    if (s.size() - pos < 5) { error_pos = pos; return false; }
                    for (int i = 1; i < 5; ++i)
                        if (!hex_digit(s[pos + i])) { error_pos = pos; return false; }
                    pos += 5;
                    continue;
                }
                if (e != '"' && e != '\\' && e != '/' && e != 'b' && e != 'f' && e != 'n' && e != 'r' && e != 't') {
                    error_pos = pos;
                    return false;
                }
                ++pos;
                continue;
            }
            if (static_cast<unsigned char>(c) < 0x20) { error_pos = pos; return false; }
            ++pos;
        }
        error_pos = pos;
        return false; // unterminated string
    }
    [[nodiscard]] bool parse_number()
    {
        if (pos >= s.size()) { error_pos = pos; return false; }
        if (s[pos] == '-') ++pos;
        if (pos >= s.size()) { error_pos = pos; return false; }
        if (s[pos] == '0') {
            ++pos;
        } else if (s[pos] >= '1' && s[pos] <= '9') {
            ++pos;
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        } else {
            error_pos = pos;
            return false;
        }
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') { error_pos = pos; return false; }
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        }
        if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
            ++pos;
            if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
            if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') { error_pos = pos; return false; }
            while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') ++pos;
        }
        return true;
    }
    [[nodiscard]] bool expect_literal(std::string_view lit)
    {
        if (s.size() - pos < lit.size() || s.substr(pos, lit.size()) != lit) { error_pos = pos; return false; }
        pos += lit.size();
        return true;
    }
    [[nodiscard]] bool parse_value()
    {
        skip_ws();
        if (pos >= s.size()) { error_pos = pos; return false; }
        switch (s[pos]) {
        case '{': return parse_object();
        case '[': return parse_array();
        case '"': return parse_string();
        case 't': return expect_literal("true");
        case 'f': return expect_literal("false");
        case 'n': return expect_literal("null");
        case '-': case '0': case '1': case '2': case '3': case '4':
        case '5': case '6': case '7': case '8': case '9': return parse_number();
        default: error_pos = pos; return false;
        }
    }
    [[nodiscard]] bool parse_object()
    {
        ++pos; // '{'
        skip_ws();
        if (pos < s.size() && s[pos] == '}') { ++pos; return true; }
        for (;;) {
            skip_ws();
            if (pos >= s.size() || s[pos] != '"') { error_pos = pos; return false; }
            if (!parse_string()) return false;
            skip_ws();
            if (pos >= s.size() || s[pos] != ':') { error_pos = pos; return false; }
            ++pos;
            if (!parse_value()) return false;
            skip_ws();
            if (pos >= s.size()) { error_pos = pos; return false; }
            if (s[pos] == '}') { ++pos; return true; }
            if (s[pos] != ',') { error_pos = pos; return false; } // the exact wire break
            ++pos;
        }
    }
    [[nodiscard]] bool parse_array()
    {
        ++pos; // '['
        skip_ws();
        if (pos < s.size() && s[pos] == ']') { ++pos; return true; }
        for (;;) {
            if (!parse_value()) return false;
            skip_ws();
            if (pos >= s.size()) { error_pos = pos; return false; }
            if (s[pos] == ']') { ++pos; return true; }
            if (s[pos] != ',') { error_pos = pos; return false; }
            ++pos;
        }
    }
    [[nodiscard]] static auto hex_digit(char c) -> bool
    {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }
};

[[nodiscard]] static auto taipan_event_walk(std::string_view body) -> bool
{
    // Structural walk of the full token stream produced by taipan::codec::json_lex
    // (the same lexer the SSE/JSON tool-call path consumes). The lexer's Key vs
    // StringValue labelling is advisory (it keys off object/array context), so
    // the walk treats Key tokens as valid string values at value positions and
    // accepts Key or StringValue at the object-key slot — the guarantee we need
    // is that the WHOLE wire body reduces to one complete JSON value with no
    // leftover tokens and no structural violation (the byte-level strict
    // validator below pins exact JSON syntax: commas, braces, escapes).
    auto chunks = json_body_source(std::string{body});
    auto lexed = taipan::codec::json_lex(chunks);
    taipan::codec::event_stream es{lexed};
    es.start();
    auto head = es.pull();
    if (!head) return false;
    std::function<bool(taipan::codec::JsonEvent)> walk = [&](taipan::codec::JsonEvent ev) -> bool {
        switch (ev.kind) {
        case taipan::codec::EventKind::ObjectStart: {
            for (;;) {
                auto k = es.pull();
                if (!k) return false;
                if (k->kind == taipan::codec::EventKind::ObjectEnd) return true;
                if (k->kind != taipan::codec::EventKind::Key && k->kind != taipan::codec::EventKind::StringValue) return false;
                auto v = es.pull();
                if (!v) return false;
                if (!walk(*v)) return false;
            }
        }
        case taipan::codec::EventKind::ArrayStart: {
            for (;;) {
                auto e = es.pull();
                if (!e) return false;
                if (e->kind == taipan::codec::EventKind::ArrayEnd) return true;
                if (!walk(*e)) return false;
            }
        }
        case taipan::codec::EventKind::Key:
        case taipan::codec::EventKind::StringValue:
        case taipan::codec::EventKind::IntValue:
        case taipan::codec::EventKind::BoolValue:
        case taipan::codec::EventKind::NullValue: return true;
        default: return false;
        }
    };
    if (!walk(*head)) return false;
    return es.peek() == nullptr;
}


TEST(AgentLoop, OutgoingWireBodyIsStrictJson)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_agent_json_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // AGENTS.md / INTENTS.md carry characters that must survive JSON escaping:
    // quotes, backslashes, newlines, tabs, a control byte and a UTF-8 rune.
    write_file(tmp, "AGENTS.md",
               "AGENTS.md rules:\n"
               " - quote: \"escape me\"\n"
               " - backslash: C:\\path\\to\\tool\n"
               " - tab\there\tfield\n"
               " - utf8: \u0444\u0430\u0439\u043b\n"
               " - control: \x01\x02\x03\n");
    write_file(tmp, "INTENTS.md",
               "INTENTS.md: \u0444\u0430\u0439\u043b line\n"
               "second \"quoted\" line with \\\\backslash\\\\ and\n"
               "a trailing newline:\n"
               "control byte \x07 here\n");

    // Turn 1: worker emits a tool_call; turn 2: worker answers the tool
    // result with plain content (the second POST carries the tool message +
    // assistant tool_calls history — the exact 422 surface).
    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("run_command", R"({"command":"echo \"quoted\" && cat /tmp\\x","timeout_ms":60000})"),
        worker_content("wave done"),
    };
    std::vector<std::string> captured(script->bodies.size());
    auto rs = make_raw_scripted_server(script->bodies, captured);
    ASSERT_NE(rs.port, 0);

    auto [ctx, reg] = mount_harness(tmp, [](ToolExecutorRegistry& r) {
        r.add_tool("echo_tool", [](std::string_view /*args_json*/) -> std::expected<std::string, std::string> {
            return std::string{"echo: ok"};
        }, R"({"type":"object","properties":{"x":{"type":"string"}},"required":["x"]})", "echoes its input back");
        r.add_tool("no_desc_tool", [](std::string_view /*args_json*/) -> std::expected<std::string, std::string> {
            return std::string{"x"};
        }, R"({"type":"object"})");
    });
    HarnessConfig profiles;
    profiles.worker = worker_profile(rs.port);

    AgentLoop loop{*ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("call echo_tool once then report", "unused-checkpoint");
    ctx->dispose();
    if (rs.worker.joinable()) rs.worker.join();

    ASSERT_TRUE(result) << result.error();
    ASSERT_GE(captured.size(), 2u) << "expected two POST bodies (turn 1 + turn 2)";

    for (std::size_t i = 0; i < 2; ++i) {
        StrictJsonValidator v{captured[i]};
        EXPECT_TRUE(v.valid()) << "turn " << i << " wire body rejected at byte " << v.error_pos << ":\n"
                               << captured[i].substr(0, v.error_pos) << "\n---^^---\n" << captured[i];
        EXPECT_TRUE(taipan_event_walk(captured[i])) << "turn " << i << " taipan::codec event walk failed:\n" << captured[i];
    }

    fs::remove_all(tmp, ec);
}

// --- 8. untracked file via write_file changes git_diff and resets the watchdog --
// Regression guard for the false StuckInLoop (error="") when the agent only
// creates new files: `git diff` is blind to untracked files, so diff_text
// appends `git status --porcelain` for non-empty repos — the digest must
// change per new file and WatchdogEngine::record_step must never fire.

TEST(AgentLoop, UntrackedFileChangesDiffTextAndResetsWatchdogCounter)
{
    const fs::path repo = make_temp_repo();
    write_file(repo, "seed.txt", "seed");
    commit_all(repo, "seed");

    // Clean tree: diff_text is empty (status --porcelain adds nothing).
    EXPECT_TRUE(git::diff_text(repo.string()).empty());

    auto diff_for = [&](std::string_view name, std::string_view content) -> std::string {
        write_file(repo, name, content);
        return git::diff_text(repo.string());
    };

    taipan::watchdog::WatchdogEngine wd{3};

    const auto d1 = diff_for("untracked_a.txt", "a");
    EXPECT_FALSE(d1.empty());
    EXPECT_NE(d1.find("?? untracked_a.txt"), std::string::npos) << "diff_text: " << d1;
    const auto r1 = wd.record_step("", d1);
    EXPECT_EQ(r1.status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(wd.repeat_count(), 1u);

    // A DIFFERENT untracked file => different digest => counter resets to 1.
    const auto d2 = diff_for("untracked_b.txt", "b");
    EXPECT_NE(d2.find("?? untracked_b.txt"), std::string::npos);
    EXPECT_NE(d1, d2);
    const auto r2 = wd.record_step("", d2);
    EXPECT_EQ(r2.status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(wd.repeat_count(), 1u) << "state change must reset the counter";

    // Third different file: still Ok — no StuckInLoop over 3 new-file steps.
    const auto d3 = diff_for("untracked_c.txt", "c");
    EXPECT_NE(d3.find("?? untracked_c.txt"), std::string::npos);
    const auto r3 = wd.record_step("", d3);
    EXPECT_EQ(r3.status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(wd.repeat_count(), 1u);

    // Control: the same engine fed 6 identical empty-error digests DOES fire
    // StuckInLoop at the loose success threshold (read-only steps), while 3
    // identical empty-error steps stay Ok (no false rollback over a
    // compile-run-verify cycle).
    taipan::watchdog::WatchdogEngine same{3};
    EXPECT_EQ(same.record_step("", d1).status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(same.record_step("", d1).status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(same.record_step("", d1).status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(same.record_step("", d1).status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(same.record_step("", d1).status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(same.record_step("", d1).status, taipan::watchdog::WatchdogStatus::StuckInLoop);

    // And the tight error path is untouched: 3 identical *failing* steps fire.
    taipan::watchdog::WatchdogEngine err_path{3};
    EXPECT_EQ(err_path.record_step("boom", d1).status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(err_path.record_step("boom", d1).status, taipan::watchdog::WatchdogStatus::Ok);
    EXPECT_EQ(err_path.record_step("boom", d1).status, taipan::watchdog::WatchdogStatus::StuckInLoop);

    // The porcelain status the digest appends matches `git status --porcelain`.
    auto [scode, sout] = git_capture(repo, "status --porcelain");
    (void)scode;
    EXPECT_NE(sout.find("?? untracked_a.txt"), std::string::npos);
    EXPECT_NE(sout.find("?? untracked_b.txt"), std::string::npos);
    EXPECT_NE(sout.find("?? untracked_c.txt"), std::string::npos);

    std::error_code ec;
    fs::remove_all(repo, ec);
}

// --- 9. exact duplicate tool calls: note on the 2nd and 3rd repeat only -------
// Regression guard for mid-size models re-reading / re-running the same file:
// AgentLoop tracks prev_tool_name/prev_tool_args and, on the EXACT same call
// with identical arguments the 2nd or 3rd time in a row, appends the `note`
// field to the tool result JSON (the tool message the model sees on the wire).
// The 1st call and a 4th identical repeat are never annotated (the watchdog
// owns 4+ repeats). The counter is exercised here behaviourally (4 identical
// tool calls MUST all reach the tool — the loop is not broken by the guard)
// and, for the exact 2nd/3rd-only truth table, via the pure counter unit test
// below (no fragile wire-body scraping; the wire bodies are not captured by
// the scripted Http1Server mock).

TEST(AgentLoop, DuplicateExactToolCallNoteOnSecondAndThirdRepeatOnly)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_agent_dup_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // Four identical tool_calls in a row, then the model reports done.
    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("echo_tool", "{}"),   // turn 1: 1st call — no note
        worker_tool_call("echo_tool", "{}"),   // turn 2: 2nd call — NOTE
        worker_tool_call("echo_tool", "{}"),   // turn 3: 3rd call — NOTE
        worker_tool_call("echo_tool", "{}"),   // turn 4: 4th call — no note
        worker_content("wave done after repeats"),
    };
    auto mock = make_scripted_server(script);
    ASSERT_NE(mock.port, 0);

    std::atomic<int> tool_calls{0};
    auto [ctx, reg] = mount_harness(tmp, [&](ToolExecutorRegistry& r) {
        r.add_tool("echo_tool", [&tool_calls](std::string_view /*args_json*/) -> std::expected<std::string, std::string> {
            tool_calls.fetch_add(1, std::memory_order_relaxed);
            return std::string{"echo: ok"};
        }, R"({"type":"object"})", "echoes its input back");
    });
    HarnessConfig profiles;
    profiles.worker = worker_profile(mock.port);

    AgentLoop loop{*ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("call echo_tool four times then report", "unused-checkpoint");
    ctx->dispose();
    mock.server->stop(); mock.server->join();

    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->find("wave done after repeats"), std::string::npos);
    // The guard must not swallow any tool turn: all four identical calls reach
    // the tool (the model then stops on its own content).
    EXPECT_EQ(tool_calls.load(), 4) << "all four identical tool calls must execute";

    fs::remove_all(tmp, ec);
}

// --- 9b. pure duplicate counter: note flag exactly on the 2nd/3rd repeat -------
// Direct unit coverage of detail::count_consecutive_duplicate — the exact truth
// table the spec asks for: the note flag is true on the 2nd and 3rd CONSECUTIVE
// identical call only; any divergent call (name or arguments) resets to 1; a
// 4th identical repeat is not annotated.

TEST(AgentLoop, DuplicateCounterTruthTable)
{
    using detail::count_consecutive_duplicate;

    // First call ever: counter 1, no note.
    auto [c1, n1] = count_consecutive_duplicate("", "", 0, "read_file", R"({"path":"a.txt"})");
    EXPECT_EQ(c1, 1);
    EXPECT_FALSE(n1);

    // 2nd identical repeat: counter 2, NOTE.
    auto [c2, n2] = count_consecutive_duplicate("read_file", R"({"path":"a.txt"})", c1, "read_file", R"({"path":"a.txt"})");
    EXPECT_EQ(c2, 2);
    EXPECT_TRUE(n2);

    // 3rd identical repeat: counter 3, NOTE.
    auto [c3, n3] = count_consecutive_duplicate("read_file", R"({"path":"a.txt"})", c2, "read_file", R"({"path":"a.txt"})");
    EXPECT_EQ(c3, 3);
    EXPECT_TRUE(n3);

    // 4th identical repeat: counter 4, no note (watchdog territory).
    auto [c4, n4] = count_consecutive_duplicate("read_file", R"({"path":"a.txt"})", c3, "read_file", R"({"path":"a.txt"})");
    EXPECT_EQ(c4, 4);
    EXPECT_FALSE(n4);

    // Divergent NAME resets the counter: echo_tool is a 1st call again.
    auto [c5, n5] = count_consecutive_duplicate("read_file", R"({"path":"a.txt"})", c4, "echo_tool", "{}");
    EXPECT_EQ(c5, 1);
    EXPECT_FALSE(n5);

    // After the divergent name, an identical echo_tool repeat is a 2nd call.
    auto [c6, n6] = count_consecutive_duplicate("echo_tool", "{}", c5, "echo_tool", "{}");
    EXPECT_EQ(c6, 2);
    EXPECT_TRUE(n6);

    // Divergent ARGUMENTS reset the counter even with the same tool name.
    auto [c7, n7] = count_consecutive_duplicate("echo_tool", "{}", c6, "echo_tool", R"({"x":1})");
    EXPECT_EQ(c7, 1);
    EXPECT_FALSE(n7);

    // ...and an echo_tool "{}" after the divergent arguments is a 1st call.
    auto [c8, n8] = count_consecutive_duplicate("echo_tool", R"({"x":1})", c7, "echo_tool", "{}");
    EXPECT_EQ(c8, 1);
    EXPECT_FALSE(n8);
}

// --- 10. a DIFFERENT tool call resets the duplicate counter --------------------
// After a divergent call (different name OR different arguments), the next
// identical call is treated as a 1st call again — no note. Behavioural wave:
// the loop finishes without a watchdog abort and every tool call executes.

TEST(AgentLoop, DivergentToolCallResetsDuplicateCounter)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_agent_rst_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // echo twice (note on the 2nd), then a DIFFERENT tool name resets the
    // counter, then echo again: 1st again — no note. Ends with plain content.
    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("echo_tool", "{}"),   // turn 1: 1st echo_tool — no note
        worker_tool_call("echo_tool", "{}"),   // turn 2: 2nd identical — NOTE
        worker_tool_call("other_tool", "{}"),  // turn 3: divergent name — reset
        worker_tool_call("echo_tool", "{}"),   // turn 4: echo_tool again: 1st — no note
        worker_content("done"),
    };
    auto mock = make_scripted_server(script);
    ASSERT_NE(mock.port, 0);

    std::atomic<int> echo_calls{0};
    std::atomic<int> other_calls{0};
    auto [ctx, reg] = mount_harness(tmp, [&](ToolExecutorRegistry& r) {
        r.add_tool("echo_tool", [&echo_calls](std::string_view /*args_json*/) { echo_calls.fetch_add(1, std::memory_order_relaxed); return std::string{"echo: ok"}; },
                   R"({"type":"object"})", "echoes");
        r.add_tool("other_tool", [&other_calls](std::string_view /*args_json*/) { other_calls.fetch_add(1, std::memory_order_relaxed); return std::string{"other: ok"}; },
                   R"({"type":"object"})", "other");
    });
    HarnessConfig profiles;
    profiles.worker = worker_profile(mock.port);

    AgentLoop loop{*ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("reset the duplicate counter on divergent calls", "unused-checkpoint");
    ctx->dispose();
    mock.server->stop(); mock.server->join();

    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->find("done"), std::string::npos);
    EXPECT_EQ(echo_calls.load(), 3) << "echo_tool must execute on turns 1, 2 and 4";
    EXPECT_EQ(other_calls.load(), 1) << "other_tool must execute exactly once (the divergent reset)";

    fs::remove_all(tmp, ec);
}

// --- 11. WaveQueue forwards step progress to the CLI callback during the wave --
// The CLI subscribes via WaveQueue's on_step callback; WaveQueue owns the fresh
// per-wave Context where AgentLoop emits StepCompletedEvent, so without the
// forwarding the outer CLI never saw `[step] <tool> ok` lines (Wave 4.4 fix).

TEST(WaveQueue, StepProgressForwardedToCallbackDuringRun)
{
    const fs::path repo = make_temp_repo();
    write_file(repo, "seed.txt", "seed");
    commit_all(repo, "seed");

    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("write_file", R"({"path":"wave1.txt","content":"committed-v1"})"),  // turn 1
        worker_content("wave 1 done"),                           // turn 2
    };
    auto mock = make_scripted_server(script);
    ASSERT_NE(mock.port, 0);

    auto [ctx_holder, reg] = mount_harness(repo);
    (void)ctx_holder;

    std::vector<StepCompletedEvent> steps;
    std::vector<WatchdogAlertEvent> alerts;
    WaveQueue queue{repo.string(), {{"echo once then report"}},
                    [&](const StepCompletedEvent& e) { steps.push_back(e); },
                    [&](const WatchdogAlertEvent& e) { alerts.push_back(e); }};
    HarnessConfig profiles;
    profiles.worker = worker_profile(mock.port);

    auto result = queue.run(profiles, *reg, 8);
    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->back().find("wave 1 done"), std::string::npos);

    // The step event reached the CLI callback DURING the wave (synchronous bus).
    ASSERT_FALSE(steps.empty()) << "no StepCompletedEvent was forwarded from the wave's internal Context";
    EXPECT_EQ(steps.back().tool_name, "write_file");
    EXPECT_TRUE(steps.back().error_text.empty()) << "last step must be ok, got: " << steps.back().error_text;
    EXPECT_EQ(steps.back().wave_goal, "echo once then report");
    EXPECT_TRUE(alerts.empty()) << "no watchdog alert for a single successful step";

    mock.server->stop(); mock.server->join();
}

// --- 12. WaveQueue forwards watchdog alerts to the CLI callback on abort -------
// 3 identical failing steps trip the WatchdogPlugin (threshold 3) with NO
// architect configured; the aborting wave must forward the WatchdogAlertEvent
// to the on_watchdog_alert callback (the CLI prints `[watchdog] ...` live).

TEST(WaveQueue, WatchdogAlertForwardedToCallbackOnAbort)
{
    const fs::path repo = make_temp_repo();
    write_file(repo, "seed.txt", "seed");
    commit_all(repo, "seed");

    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("fail_tool", "{}"),  // boom #1
        worker_tool_call("fail_tool", "{}"),  // boom #2
        worker_tool_call("fail_tool", "{}"),  // boom #3 -> watchdog abort
        worker_content("never reached"),
    };
    auto mock = make_scripted_server(script);
    ASSERT_NE(mock.port, 0);

    auto [ctx_holder, reg] = mount_harness(repo, [](ToolExecutorRegistry& r) {
        r.add_tool("fail_tool", [](std::string_view /*args_json*/) { return std::unexpected(std::string{"boom"}); },
                   R"({"type":"object"})");
    });
    (void)ctx_holder;

    std::vector<StepCompletedEvent> steps;
    std::vector<WatchdogAlertEvent> alerts;
    WaveQueue queue{repo.string(), {{"fail three times"}},
                    [&](const StepCompletedEvent& e) { steps.push_back(e); },
                    [&](const WatchdogAlertEvent& e) { alerts.push_back(e); }};
    HarnessConfig profiles;
    profiles.worker = worker_profile(mock.port);

    auto result = queue.run(profiles, *reg, 8);
    EXPECT_FALSE(result);
    EXPECT_NE(result.error().find("watchdog abort"), std::string::npos) << "abort report: " << result.error();

    // All three failing steps were forwarded live, plus the alert itself.
    EXPECT_EQ(steps.size(), 3u) << "every failing step must reach the CLI feed";
    for (const auto& s : steps) {
        EXPECT_EQ(s.tool_name, "fail_tool");
        EXPECT_EQ(s.error_text, "boom");
    }
    ASSERT_FALSE(alerts.empty()) << "the WatchdogAlertEvent never reached the CLI callback";
    EXPECT_NE(alerts.front().summary.find("Stuck"), std::string::npos) << "alert summary: " << alerts.front().summary;

    mock.server->stop(); mock.server->join();
}
