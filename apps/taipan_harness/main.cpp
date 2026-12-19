// SPDX-License-Identifier: MIT
// apps/taipan_harness — Wave 4.3 live harness CLI/TUI.
//
// `taipan_harness` mounts the Wave-4.2c microkernel (BuiltinToolsPlugin +
// WatchdogPlugin) and the Wave-4.3 McpClientPlugin (live MCP stdio/HTTP servers
// + the `register_mcp_plugin` hot-reload tool), then either runs ONE wave
// (`--wave "<task>"`, auto commit/rollback by WaveQueue) or an interactive REPL
// that reads one wave goal per stdin line and prints compact progress: tool
// steps, WatchdogPlugin firings, the wave verdict and the final git diff.

#include "taipan/harness/app_config.hpp"
#include "taipan/harness/builtin_tools.hpp"
#include "taipan/harness/git_utils.hpp"
#include "taipan/harness/mcp_client_plugin.hpp"
#include "taipan/harness/wave_queue.hpp"
#include "taipan/harness/watchdog_plugin.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace taipan::harness;

namespace {

constexpr std::size_t kMaxEchoBytes = 512UL;

[[nodiscard]] auto read_file_text(const std::filesystem::path& p) -> std::string
{
    std::ifstream in{p, std::ios::binary};
    if (!in) return {};
    std::string out;
    out.reserve(4096);
    char buf[4096];
    while (in && out.size() < (64UL << 10)) {
        in.read(buf, static_cast<std::streamsize>(std::min(sizeof(buf), (64UL << 10) - out.size())));
        out.append(buf, static_cast<std::size_t>(in.gcount()));
    }
    return out;
}

[[nodiscard]] auto load_app_config(const std::filesystem::path& p) -> std::optional<AppConfig>
{
    if (std::filesystem::exists(p)) {
        const auto doc = read_file_text(p);
        if (auto r = parse_app_config(doc)) return *std::move(r);
        std::cerr << "taipan_harness: cannot parse config " << p << " (using empty defaults)\n";
    } else {
        std::cerr << "taipan_harness: config " << p << " not found — running with empty defaults\n";
    }
    return AppConfig{};
}

[[nodiscard]] auto print_diff_brief(std::string_view repo_dir) -> std::string
{
    const auto full = taipan::harness::git::diff_text(repo_dir);
    if (full.empty()) return std::string{"(working tree clean)"};
    std::string head = full.size() > kMaxEchoBytes ? std::string{full.substr(0, kMaxEchoBytes)} + "\n...(diff truncated)"
                                                   : std::string{full};
    return head;
}

void mount_harness(Context& ctx, const std::filesystem::path& repo_dir,
                   AppConfig& cfg, const std::string& config_path)
{
    ctx.install(std::make_unique<WatchdogPlugin>(repo_dir.string()));
    ctx.install(std::make_unique<McpClientPlugin>(cfg, config_path));
    // The per-step / per-alert live feed is wired in run_one_wave via the
    // WaveQueue on_step / on_watchdog_alert callbacks: WaveQueue owns the fresh
    // per-wave Context where AgentLoop emits StepCompletedEvent, so a
    // subscription on this outer Context never saw them (Wave 4.4 fix).
}

[[nodiscard]] auto run_one_wave(Context& ctx, ToolExecutorRegistry& reg, AppConfig& cfg,
                                const std::filesystem::path& repo_dir, std::string_view goal, int max_turns, bool verbose) -> bool
{
    // Live progress feed (compact TUI vocabulary, AGENTS.md §3: no per-token
    // chatter — one line per step / alert at most). The tool name rides
    // StepCompletedEvent, so the CLI shows which tool ran and whether it
    // succeeded before the final [commit] / [rollback] line. With `--verbose`
    // the raw arguments_json preview (first 120 characters) rides along.
    // The callbacks receive the events forwarded from the wave's internal
    // Context bus — without this forwarding the outer CLI never saw step
    // progress.
    WaveQueue queue{repo_dir.string(), {Wave{std::string{goal}}},
                    [&](const StepCompletedEvent& e) {
                        if (!verbose) {
                            if (e.error_text.empty()) std::cout << "[step] " << e.tool_name << " ok\n";
                            else std::cout << "[step] " << e.tool_name << " error: " << e.error_text.substr(0, 220) << '\n';
                        } else {
                            // AGENTS.md §3: stdout only, fflush so the line
                            // lands in the terminal immediately (no file logs).
                            // The whole preview is materialised into an owned
                            // std::string first: passing a string_view taken
                            // from a prvalue .substr() straight into the `<<`
                            // chain dangles under ASan (libstdc++ picks the
                            // string_view overload for the preview argument).
                            const std::string args_preview{e.arguments_json.substr(0, 120)};
                            std::string line;
                            line.reserve(64 + e.tool_name.size() + args_preview.size());
                            line += "[step] ";
                            line += e.tool_name;
                            line += "(";
                            line += args_preview;
                            if (e.error_text.empty()) {
                                line += ") -> ok";
                            } else {
                                line += ") -> error: ";
                                line += e.error_text.substr(0, 220);
                            }
                            std::cout << line << '\n';
                        }
                        std::fflush(stdout);   // AGENTS.md §3: each progress line lands in the terminal immediately
                    },
                    [&](const WatchdogAlertEvent& e) {
                        std::cout << "[watchdog] " << e.summary.substr(0, 220) << '\n';
                        std::fflush(stdout);
                    }};
    auto result = queue.run(cfg.profiles, reg, max_turns, verbose);
    if (!result) {
        std::cout << "[rollback] wave aborted: " << result.error().substr(0, 400) << '\n';
        return false;
    }
    std::cout << "[commit] " << result->back().substr(0, 400) << '\n';
    return true;
}

} // namespace

auto main(int argc, char* argv[]) -> int
{
    std::span<char*> args{argv, static_cast<std::size_t>(argc)};
    std::filesystem::path config_path = "taipan.json";
    std::optional<std::string> wave_text;
    std::filesystem::path repo_dir = std::filesystem::current_path();
    bool verbose = false;
    std::optional<std::int64_t> cli_max_turns;

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if ((arg == "--config" || arg == "--config") && i + 1 < args.size()) {
            config_path = args[++i];
        } else if (arg == "--wave" && i + 1 < args.size()) {
            wave_text = args[++i];
        } else if (arg == "--repo" && i + 1 < args.size()) {
            repo_dir = args[++i];
        } else if (arg == "--max-turns" && i + 1 < args.size()) {
            cli_max_turns = std::stoll(args[++i]);
        } else if (arg == "--verbose") {
            verbose = true;
        } else if (arg == "--help") {
            std::cout << "taipan_harness (Wave 4.3): --config <path> (default taipan.json)\n"
                      << "  --wave \"<task>\"     single wave via WaveQueue (auto commit/rollback)\n"
                      << "  --repo <dir>         git working tree (default: cwd)\n"
                      << "  --max-turns <N>      per-wave AgentLoop budget (default: taipan.json max_turns / 32)\n"
                      << "  --verbose            print tool-call arguments previews and architect escalation hints\n"
                      << "  no --wave            REPL: one wave goal per stdin line (exit/quit)\n";
            return EXIT_SUCCESS;
        }
    }

    repo_dir = std::filesystem::absolute(repo_dir);
    auto cfg_opt = load_app_config(config_path);
    if (!cfg_opt) return EXIT_FAILURE;
    AppConfig& cfg = *cfg_opt;
    // Priority: CLI --max-turns > taipan.json max_turns > built-in default 32.
    const int max_turns = cli_max_turns ? static_cast<int>(*cli_max_turns) : static_cast<int>(cfg.max_turns);

    auto tools = std::make_unique<BuiltinToolsPlugin>(repo_dir.string());

    Context ctx;
    ctx.install(std::move(tools));
    ToolExecutorRegistry* reg = ctx.registry().inject<ToolExecutorRegistry>();
    mount_harness(ctx, repo_dir, cfg, config_path.string());

    if (wave_text) {
        const bool ok = run_one_wave(ctx, *reg, cfg, repo_dir, *wave_text, max_turns, verbose);
        std::cout << "[diff]\n" << print_diff_brief(repo_dir.string()) << '\n';
        ctx.dispose();
        return ok ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    // REPL: one wave per line, compact progress + final diff/commit line; the
    // verbose flag is forwarded to every run_one_wave call unchanged.
    std::cout << "taipan_harness REPL (Wave 4.3) — one wave goal per line, 'exit' to quit\n";
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        if (line == "exit" || line == "quit") break;
        const bool ok = run_one_wave(ctx, *reg, cfg, repo_dir, line, max_turns, verbose);
        std::cout << "[diff]\n" << print_diff_brief(repo_dir.string()) << '\n';
        if (!ok) std::cout << "(wave failed — rolled back to the wave checkpoint)\n";
    }
    ctx.dispose();
    return EXIT_SUCCESS;
}
