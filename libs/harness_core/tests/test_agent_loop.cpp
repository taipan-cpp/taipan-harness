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
#include "taipan/harness/wave_queue.hpp"
#include "taipan/harness/watchdog_plugin.hpp"
#include "taipan/http1/server.hpp"
#include "taipan/llm/llm_client.hpp"
#include "taipan/llm/provider_config.hpp"
#include "taipan/web/ports.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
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

[[nodiscard]] static auto git_capture(const fs::path& repo, std::string_view args) -> std::pair<int, std::string>
{
    std::string cmd = "git -C '" + repo.string() + "' " + std::string{args} + " 2>/dev/null";
    std::string out;
    std::array<char, 256> buf{};
    if (FILE* f = ::popen(cmd.c_str(), "r"); f) {
        while (int n = static_cast<int>(std::fread(buf.data(), 1, buf.size(), f))) out.append(buf.data(), n);
        const int st = ::pclose(f);
        return {(st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : 127, out};
    }
    return {127, {}};
}

[[nodiscard]] static auto git_status(const fs::path& repo, std::string_view args) -> int
{
    std::string cmd = "git -C '" + repo.string() + "' " + std::string{args} + " >/dev/null 2>&1";
    const int st = std::system(cmd.c_str());
    return (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : 127;
}

[[nodiscard]] static auto make_temp_repo() -> fs::path
{
    const fs::path repo = fs::temp_directory_path() / ("taipan_wave42c_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(repo, ec);
    fs::create_directories(repo, ec);
    if (git_status(repo, "init -q") != 0) throw std::runtime_error("git init failed");
    git_status(repo, "config user.name test");
    git_status(repo, "config user.email test@example.com");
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
    if (git_status(repo, "commit -q -m " + std::string{message}) != 0) throw std::runtime_error("git commit failed");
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