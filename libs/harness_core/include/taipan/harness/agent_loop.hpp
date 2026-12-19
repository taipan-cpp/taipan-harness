// SPDX-License-Identifier: MIT
// libs/harness_core — AgentLoop (Wave 4.2c): the dual-LLM agent loop.
//
// Behaviour (per AGENTS.md Wave 4.2c plan, INTENTS.md §2/§3):
//   * loads the project instructions (AGENTS.md, INTENTS.md) from repo_dir into
//     the system context automatically (bounded read, never a giant log);
//   * runs the chat loop against taipan::llm (profile = worker), passing the
//     schemas of the tools registered in the ToolExecutorRegistry;
//   * on malformed_json from the Fail-Fast SSE parser, the diagnostics are
//     returned to the model immediately — the tool is NEVER called;
//   * every tool step emits StepCompletedEvent (-> WatchdogPlugin);
//   * on WatchdogAlertEvent: an `architect` profile in HarnessConfig gets one
//     compressed-dump escalation (wave goal + last git diff + error text) and
//     the loop continues; a missing architect — or a *repeat* loop after the
//     hint — rolls back to the wave's git checkpoint via
//     WatchdogEngine::rollback_to_checkpoint and aborts the wave with a short
//     report.
//
// Reflection-free TU (AGENTS.md §4): the schema strings are owned by the
// registry; the LLM transport lives in taipan::llm; git plumbing in git_utils.

#ifndef TAIPAN_HARNESS_AGENT_LOOP_HPP
#define TAIPAN_HARNESS_AGENT_LOOP_HPP

#include "taipan/harness/builtin_tools.hpp"
#include "taipan/harness/context.hpp"
#include "taipan/harness/watchdog_plugin.hpp"
#include "taipan/llm/llm_client.hpp"
#include "taipan/llm/provider_config.hpp"

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace taipan::harness {

// --- duplicate-call detector (Wave 4.4 guard) -----------------------------------
// Pure counter shared by AgentLoop::run() and the unit tests: `prev_count` is
// the consecutive-repeat counter from the previous call (0 for a fresh loop),
// `prev_name`/`prev_args` the previous tool call. An EXACT repeat (same name
// AND same arguments_json) bumps the counter; anything else resets it to 1.
// The returned `note` flag is true exactly on the 2nd and 3rd consecutive
// identical repeats — AgentLoop attaches the "do not repeat" note to the tool
// result JSON on those turns only; a 4th identical repeat is left to the
// watchdog (its threshold 3 fires on identical *error* states, this guard is
// the model-facing nudge before that).
namespace detail {

[[nodiscard]] inline auto count_consecutive_duplicate(std::string_view prev_name, std::string_view prev_args,
                                                      int prev_count, std::string_view name, std::string_view args)
    -> std::pair<int, bool>
{
    int count = (name == prev_name && args == prev_args) ? prev_count + 1 : 1;
    return {count, count >= 2 && count <= 3};
}

} // namespace detail

class AgentLoop {
  public:
    /// `profiles.worker` drives the loop; `profiles.architect` (optional) is
    /// the escalation target. `repo_dir` is the git working tree for diffs and
    /// rollbacks. `max_turns` caps the worker loop so a runaway wave cannot
    /// spin forever (INTENTS.md §2.3: no runaway output). The default is 32
    /// (external review finding #3); taipan.json `max_turns` and the CLI
    /// `--max-turns <N>` flag override it.
    struct Config {
        taipan::llm::HarnessConfig profiles{};
        std::string repo_dir;
        int max_turns{32};
        bool verbose{false};  // Wave 4.4: --verbose CLI feed (tool args preview + architect hint), stdout only
    };

    AgentLoop(Context& ctx, ToolExecutorRegistry& tools, Config cfg);
    ~AgentLoop();

    AgentLoop(const AgentLoop&) = delete;
    AgentLoop& operator=(const AgentLoop&) = delete;
    AgentLoop(AgentLoop&&) = delete;
    AgentLoop& operator=(AgentLoop&&) = delete;

    /// Runs one wave. `goal` is the wave task (also rides the alert dump);
    /// `checkpoint_hash` is the git HEAD the WatchdogEngine rolls back to when
    /// the wave must abort (WaveQueue pins it before each wave). On success the
    /// final assistant content is the wave report; on abort the error carries
    /// the short rollback report.
    [[nodiscard]] auto run(std::string_view goal, std::string_view checkpoint_hash)
        -> std::expected<std::string, std::string>;

  private:
    [[nodiscard]] auto system_message(std::string_view goal) const -> std::string;
    [[nodiscard]] auto tools_text() const -> std::string;
    [[nodiscard]] auto tools_json() const -> std::string;
    [[nodiscard]] auto messages_json() const -> std::string;
    [[nodiscard]] auto post_worker(std::string_view messages_json) -> taipan::llm::LlmResult;
    [[nodiscard]] auto post_architect(std::string_view user_text) -> std::expected<std::string, std::string>;
    [[nodiscard]] auto git_diff() const -> std::string;
    [[nodiscard]] auto handle_alerts() -> std::expected<void, std::string>;
    void record_step(std::string_view tool_name, std::string_view arguments_json, std::string_view error_text);
    [[nodiscard]] auto tool_result_json(std::string_view result_json, bool ok) const -> std::string;

    Context& ctx_;
    ToolExecutorRegistry& tools_;
    Config cfg_;
    taipan::llm::LlmClient client_;
    std::vector<taipan::llm::ChatMessage> history_;
    int alert_count_{0};
    WatchdogAlertEvent last_alert_{};
    bool escalated_once_{false};
    std::string prev_tool_name_;
    std::string prev_tool_args_;
    int prev_repeat_count_{0};
    std::string checkpoint_hash_;
    std::string wave_goal_;
};

} // namespace taipan::harness

#endif // TAIPAN_HARNESS_AGENT_LOOP_HPP
