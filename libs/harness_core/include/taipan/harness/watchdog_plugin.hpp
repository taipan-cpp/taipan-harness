// SPDX-License-Identifier: MIT
// libs/harness_core — WatchdogPlugin (Wave 4.2c): the "Digital Shepherd" plugin.
//
// A thin IPlugin wrapper around taipan::watchdog::WatchdogEngine (INTENTS.md §2
// isolation: harness_core is the ONLY layer allowed to combine taipan::llm and
// taipan::watchdog). The policy (architect escalation vs git rollback) lives in
// AgentLoop on the same EventBus — the plugin only counts identical steps and
// barks (emits WatchdogAlertEvent) when the engine fires StuckInLoop.
//
// Two events (kept in this header so any plugin/loop can emit/subscribe):
//   * StepCompletedEvent  — emitted by AgentLoop after every tool step;
//   * WatchdogAlertEvent  — emitted by this plugin when the repeat detector
//     fires (the compressed digest rides along for the escalation dump).

#ifndef TAIPAN_HARNESS_WATCHDOG_PLUGIN_HPP
#define TAIPAN_HARNESS_WATCHDOG_PLUGIN_HPP

#include "taipan/harness/context.hpp"
#include "taipan/watchdog/watchdog.hpp"

#include <cstddef>
#include <string>

namespace taipan::harness {

/// Emitted by AgentLoop after every tool step (success or error). `error_text`
/// is empty on success (a different state resets the watchdog counter);
/// `git_diff` is the current `git diff` of the repo (empty when clean);
/// `tool_name` is the executed tool (CLI live-progress feed); `wave_goal`
/// carries the running wave's goal for the alert dump.
struct StepCompletedEvent {
    std::string error_text;
    std::string git_diff;
    std::string tool_name;
    std::string wave_goal;
    std::string arguments_json;  // Wave 4.4: raw arguments_json of the tool call (CLI --verbose feed)
};

/// Emitted by WatchdogPlugin when the repeat detector fires StuckInLoop. The
/// AgentLoop consumes it on the same bus and decides: architect hint (first
/// alert, architect profile configured) or git rollback + wave abort.
struct WatchdogAlertEvent {
    std::string summary;     // compressed digest from WatchdogReport::summary
    std::string error_text;
    std::string git_diff;
    std::string wave_goal;
};

/// Thin plugin: on_mount subscribes to StepCompletedEvent, feeds the
/// (error_text, git_diff) state pair into WatchdogEngine::record_step and, on
/// StuckInLoop, emits WatchdogAlertEvent on the context's EventBus. The engine
/// applies the tight error_threshold (default 3) when error_text is non-empty
/// and the loose success_threshold (default 6) for empty-error read-only steps.
class WatchdogPlugin final : public IPlugin {
  public:
    explicit WatchdogPlugin(std::string repo_dir, std::size_t error_threshold = 3, std::size_t success_threshold = 6);

    void on_mount(Context& ctx) override;
    void on_dispose() noexcept override {}  // owns nothing outside the engine

    [[nodiscard]] auto engine() noexcept -> taipan::watchdog::WatchdogEngine& { return engine_; }
    [[nodiscard]] auto repo_dir() const noexcept -> const std::string& { return repo_dir_; }

  private:
    std::string repo_dir_;
    taipan::watchdog::WatchdogEngine engine_;
};

} // namespace taipan::harness

#endif // TAIPAN_HARNESS_WATCHDOG_PLUGIN_HPP