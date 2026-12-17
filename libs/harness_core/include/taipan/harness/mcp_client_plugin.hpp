// SPDX-License-Identifier: MIT
// libs/harness_core — McpClientPlugin (Wave 4.3): live MCP client + hot-reload.
//
// `McpClientPlugin` is an IPlugin that, on on_mount(Context&):
//   * connects every McpServerConfig in AppConfig::mcp_servers
//     — stdio: spawns the command as a child process (own process group,
//       INTENTS.md §2 kill discipline) and speaks NDJSON JSON-RPC 2.0 over the
//       pipes; streamable HTTP: POST /mcp with Mcp-Session-Id tracking —
//   * runs `initialize` + `tools/list` on each connection;
//   * registers every discovered tool in the Context's ToolExecutorRegistry
//     (borrowed service) under `<server>__<tool>` (bare `<tool>` when the
//     server name is empty), forwarding `tools/call` through the live conn;
//   * mounts the built-in `register_mcp_plugin` tool: the agent can hot-plug a
//     new MCP server (stdio or http) without restarting the Context — the new
//     tools land in the same live registry and the server config is appended
//     to taipan.json (ARCHITECTURE.md §4 self-extension).
//
// Layer discipline: this TU combines taipan::harness (microkernel) +
// taipan::mcp (JSON-RPC envelope + transport base) — exactly the aggregation
// the microkernel layer is FOR (INTENTS.md §2). No taipan::mcp headers leak
// into taipan::llm/taipan::watchdog, and the POSIX surface (fork/exec/pipe/
// socket) lives only in this .cpp (mirrors src/builtin_tools.cpp).

#ifndef TAIPAN_HARNESS_MCP_CLIENT_PLUGIN_HPP
#define TAIPAN_HARNESS_MCP_CLIENT_PLUGIN_HPP

#include "taipan/harness/app_config.hpp"
#include "taipan/harness/builtin_tools.hpp"
#include "taipan/harness/context.hpp"
#include "taipan/harness/mcp_client_url_parts.hpp"

#include <chrono>
#include <expected>
#include <string_view>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace taipan::harness {

// Line buffer over a fd (stdio child stdout / HTTP body drain), shared by the plugin TU.

// One discovered MCP tool: `name` + raw inputSchema JSON text (may be empty).
struct McpToolEntry {
    std::string name;
    std::string input_schema;
};

// One live MCP connection (stdio child process or streamable HTTP session).
// The pimpl keeps POSIX/types out of the header; the ctor/dtor live in the TU.
class McpServerConnection {
  public:
    McpServerConnection() noexcept;
    explicit McpServerConnection(McpServerConfig cfg) noexcept : cfg_{std::move(cfg)} {}
    ~McpServerConnection() noexcept;

    McpServerConnection(const McpServerConnection&) = delete;
    McpServerConnection& operator=(const McpServerConnection&) = delete;
    McpServerConnection(McpServerConnection&& other) noexcept;
    McpServerConnection& operator=(McpServerConnection&& other) noexcept;

    // --- factory connectors ----------------------------------------------------
    [[nodiscard]] static auto launch_stdio(const McpServerConfig& cfg)
        -> std::expected<std::shared_ptr<McpServerConnection>, std::string>;
    [[nodiscard]] static auto connect_http(const McpServerConfig& cfg)
        -> std::expected<std::shared_ptr<McpServerConnection>, std::string>;

    // --- MCP lifecycle ---------------------------------------------------------
    [[nodiscard]] auto initialize() -> std::expected<void, std::string>;
    [[nodiscard]] auto list_tools() -> std::expected<std::vector<McpToolEntry>, std::string>;
    [[nodiscard]] auto call_tool(std::string_view tool_name, std::string_view arguments_json)
        -> std::expected<std::string, std::string>;

    [[nodiscard]] auto name() const noexcept -> const std::string& { return cfg_.name; }
    void kill() noexcept;  // hard-kill the child group / close the socket; idempotent

  private:
public:
    // Pimpl payload kept deliberately primitive (int/pid_t/std::string) so the
    // header stays self-contained and the type is complete at every TU that
    // includes this header (g++-16 rejects `unique_ptr<Incomplete>` deletion
    // in inline dtors). POSIX close/kill lives only in the .cpp.
    struct Impl {
        enum class Kind { Stdio, Http };
        Kind kind{Kind::Stdio};
        pid_t child_pid{0};
        int child_stdin{-1};
        int child_stdout{-1};
        std::string read_buf;      // line-buffer state for child stdout / http body
        int reader_fd{-1};         // fd the line reader drains (== child_stdout / http_sock)
        taipan::harness::McpClientUrlParts http_target; // needs app_config.hpp — already included
        int http_sock{-1};
        std::string session_id;
        int next_id{1};
        std::string http_response;

        auto exchange(std::string_view request, std::chrono::milliseconds budget)
            -> std::expected<std::string, std::string>;

      private:
        auto exchange_http(std::string_view request, std::chrono::milliseconds budget)
            -> std::expected<std::string, std::string>;
    };
    std::unique_ptr<Impl> impl_;
    McpServerConfig cfg_;
};

// Registers MCP connections' tools into the live ToolExecutorRegistry and owns
// the `register_mcp_plugin` built-in hot-reload tool.
class McpClientPlugin final : public IPlugin {
  public:
    explicit McpClientPlugin(AppConfig cfg, std::string config_path = "taipan.json");
    ~McpClientPlugin() override;

    McpClientPlugin(const McpClientPlugin&) = delete;
    McpClientPlugin& operator=(const McpClientPlugin&) = delete;
    McpClientPlugin(McpClientPlugin&&) = delete;
    McpClientPlugin& operator=(McpClientPlugin&&) = delete;

    void on_mount(Context& ctx) override;
    void on_dispose() noexcept override;

    [[nodiscard]] auto registry() noexcept -> ToolExecutorRegistry* { return registry_; }
    [[nodiscard]] auto connected_count() const noexcept -> int { return connected_count_; }
    [[nodiscard]] auto has_server(std::string_view name) const noexcept -> bool;

  private:
    AppConfig cfg_;
    std::string config_path_;
    ToolExecutorRegistry* registry_{nullptr};
    int connected_count_{0};
    std::vector<std::shared_ptr<McpServerConnection>> connections_;

    void register_server_tools(std::shared_ptr<McpServerConnection> conn);
    [[nodiscard]] auto hot_plug_server(const McpServerConfig& s) -> std::expected<int, std::string>;
    void persist_server_config(const McpServerConfig& s);

    [[nodiscard]] static auto parse_register_args(std::string_view args_json) -> std::expected<McpServerConfig, std::string>;
};

} // namespace taipan::harness

#endif // TAIPAN_HARNESS_MCP_CLIENT_PLUGIN_HPP