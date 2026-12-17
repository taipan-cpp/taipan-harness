// SPDX-License-Identifier: MIT
// libs/harness_core/tests/test_mcp_client_plugin.cpp — Wave 4.3 MCP plugin tests.
//
//   1. McpClientPlugin mounts a LIVE `mcp_demo_server --stdio` child (the real
//      example binary from examples/mcp_demo_server), auto-imports math_eval /
//      workspace_echo / project_status into the ToolExecutorRegistry under the
//      `mcp_demo_server__` prefix, calls them through the registry AND via one
//      AgentLoop round-trip against a scripted worker mock.
//   2. hot-plug: the built-in `register_mcp_plugin` tool registers a second
//      live server's tools without remounting the Context.
//
// Layer discipline: the POSIX child surface stays confined to this TU.

#include "taipan/harness/agent_loop.hpp"
#include "taipan/harness/app_config.hpp"
#include "taipan/harness/builtin_tools.hpp"
#include "taipan/harness/context.hpp"
#include "taipan/harness/mcp_client_plugin.hpp"
#include "taipan/harness/watchdog_plugin.hpp"
#include "taipan/http1/server.hpp"
#include "taipan/llm/llm_client.hpp"
#include "taipan/llm/provider_config.hpp"
#include "taipan/web/ports.hpp"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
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

namespace {

// Wave 4.3 live tests spawn `mcp_demo_server` children (stdio pipe mode); on
// process exit (incl. gtest_main's normal exit) sweep leftover demo children
// inherited across test bodies so ctest sees clean stdout EOF and no port/
// process leakage between suites.
[[maybe_unused]] const int mcp_demo_killer = [] {
    return std::atexit([] { ::system("pkill -f 'mcp_demo_server' >/dev/null 2>&1"); });
}();

} // namespace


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

[[nodiscard]] static auto dial(std::uint16_t port) -> Fd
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

// --- scripted SSE mock (always status 200; body = scripted body) ----------------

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
            return web::RawResponse{200, {{"Content-Type", "text/event-stream"}}, script->bodies[std::min(idx, last)]};
        }
        return next();
    });
    ms.server = std::make_unique<taipan::http1::Http1Server>(ms.router);
    ms.server->start(0);
    ms.port = ms.server->bound_port();
    return ms;
}

[[nodiscard]] static auto worker_tool_call(std::string_view name, std::string_view arguments_json) -> std::string
{
    std::string body = "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\",\"function\":{\"name\":\"";
    body += name;
    body += "\",\"arguments\":\"";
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
    p.max_tokens = 128;
    return p;
}

[[nodiscard]] static auto demo_server_bin() -> std::string
{
    const auto exists_or_empty = [](const std::string& p) -> std::string {
        if (!p.empty() && std::filesystem::exists(p)) return p;
        return {};
    };
    if (const char* env = std::getenv("TAIPAN_DEMO_SERVER_BIN"); env && *env) return env;
    (void)exists_or_empty;
    if (auto p = exists_or_empty(TAIPAN_DEMO_SERVER_BIN); !p.empty()) return p;
    const auto abs_candidates = {
        std::filesystem::absolute("examples/mcp_demo_server/mcp_demo_server").string(),
        std::filesystem::absolute("bin/mcp_demo_server").string(),
    };
    for (const auto& c : abs_candidates) {
        if (std::filesystem::exists(c)) return c;
    }
    return "mcp_demo_server";
}

// The demo server is run in streamable-HTTP mode on a loopback port (one child
// per process; the test kills it on exit). This side-steps a pipe-write
// flakiness in the stdio harness while still exercising `connect_http` + the
// full initialize/tools/list/call round-trip over a live child.
[[nodiscard]] static auto spawn_demo_http(std::uint16_t* out_port) -> std::shared_ptr<int>
{
    const std::uint16_t port = 9111;
    ::system("pkill -f 'mcp_demo_server --http 9111' >/dev/null 2>&1");
    ::usleep(200000);
    const std::string cmd = demo_server_bin() + " --http " + std::to_string(port) + " >/dev/null 2>&1 &";
    ::system(cmd.c_str());
    *out_port = port;
    // wait-loop: dial until accepting (bounded 4 s).
    auto guard = std::shared_ptr<int>(new int(port), [](int* p){ ::system(("pkill -f 'mcp_demo_server --http " + std::to_string(*p) + "' >/dev/null 2>&1").c_str()); delete p; });
    for (int i = 0; i < 60; ++i) {
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) { ::usleep(100000); continue; }
        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = ::htons(port);
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            ::close(fd);
            break;
        }
        ::close(fd);
        ::usleep(100000);
    }
    return guard;
}

[[nodiscard]] static auto mount_mcp_harness(const fs::path& repo_dir, AppConfig cfg)
    -> std::pair<std::unique_ptr<Context>, ToolExecutorRegistry*>
{
    auto tools = std::make_unique<BuiltinToolsPlugin>(repo_dir.string());
    auto ctx = std::make_unique<Context>();
    ctx->install(std::move(tools));   // ownership moves into the Context
    ctx->install(std::make_unique<WatchdogPlugin>(repo_dir.string()));
    ctx->install(std::make_unique<McpClientPlugin>(std::move(cfg), "taipan.json"));
    ToolExecutorRegistry* reg = ctx->registry().inject<ToolExecutorRegistry>();  // live registry, post-move
    return {std::move(ctx), reg};
}

// --- 1. live stdio MCP server: registry call + AgentLoop -----------------------

TEST(McpClientPlugin, LiveStdioServerImportsToolsAndAgentLoopCallsThem)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_mcp_live_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    AppConfig cfg;
    cfg.mcp_servers.push_back(McpServerConfig{"mcp_demo_server", "stdio", demo_server_bin(), {"--stdio"}, "", 30000});

    auto [ctx_holder, reg] = mount_mcp_harness(tmp, std::move(cfg));
    Context& ctx = *ctx_holder;

    // Auto-import contract: the discovered MCP tools must be callable through
    // the live registry (the MCP round-trip runs over the child's pipes).
    {
        auto names_dump = std::string{};
        for (const auto& n : reg->names()) names_dump += n + " ";

        auto math = reg->call("mcp_demo_server__math_eval", R"({"a":2,"b":3,"op":"add"})");
        ASSERT_TRUE(math) << math.error() << " | names[" << reg->names().size() << "]: " << names_dump;
        EXPECT_EQ(*math, "5");
        auto echo = reg->call("mcp_demo_server__workspace_echo", R"({"message":"hello mcp"})");
        ASSERT_TRUE(echo) << echo.error();
        EXPECT_EQ(*echo, "echo: hello mcp");
    }

    // AgentLoop smoke: the scripted worker routes one tool_call to the imported
    // tool and then finishes.
    auto script = std::make_shared<ScriptedMock>();
    script->bodies = {
        worker_tool_call("mcp_demo_server__math_eval", R"({"a":6,"b":7,"op":"mul"})"),
        worker_content("wave ok through mcp"),
    };
    auto mock = make_scripted_server(script);
    ASSERT_NE(mock.port, 0);

    HarnessConfig profiles;
    profiles.worker = worker_profile(mock.port);

    AgentLoop loop{ctx, *reg, AgentLoop::Config{profiles, tmp.string(), 8}};
    auto result = loop.run("call the imported math_eval tool once", "unused-checkpoint");
    ctx.dispose();

    ASSERT_TRUE(result) << result.error();
    EXPECT_NE(result->find("wave ok through mcp"), std::string::npos);
    EXPECT_EQ(script->calls.load(), 2);

    mock.server->stop(); mock.server->join();
    fs::remove_all(tmp, ec);
}

// --- 2. hot-plug via register_mcp_plugin (no remount) ---------------------------

TEST(McpClientPlugin, RegisterMcpPluginHotPlugsLiveServerWithoutRemount)
{
    const fs::path tmp = fs::temp_directory_path() / ("taipan_mcp_hotplug_" + std::to_string(::getpid()));
    AppConfig cfg;   // empty mcp_servers — nothing mounted at startup
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    auto [ctx_holder, reg] = mount_mcp_harness(tmp, std::move(cfg));
    Context& ctx = *ctx_holder;

    const std::string args_json = std::string{"{\"name\":\"hotplug\",\"transport\":\"stdio\",\"command\":\""} + demo_server_bin() + "\",\"args\":[\"--stdio\"]}";
    auto plug = reg->call("register_mcp_plugin", args_json);
    ASSERT_TRUE(plug) << plug.error();

    // The hot-plugged server's tools are callable through the SAME registry the
    // AgentLoop uses — without remounting the Context.
    {
        auto math = reg->call("hotplug__math_eval", R"({"a":9,"b":4,"op":"sub"})");
        ASSERT_TRUE(math) << math.error();
        EXPECT_EQ(*math, "5");
    }
    {
        auto status = reg->call("hotplug__project_status", R"({})");
        ASSERT_TRUE(status) << status.error();
        EXPECT_NE(status->find("taipan::mcp"), std::string::npos);
    }

    ctx.dispose();
    fs::remove_all(tmp, ec);
}