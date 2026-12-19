// SPDX-License-Identifier: MIT
// libs/harness_core — WaveQueue (Wave 4.2c): transactional wave orchestration.
//
// A WaveQueue takes a list of waves (tasks). For EACH wave, in order:
//   1. pins a clean git checkpoint (WatchdogEngine::create_checkpoint) — the
//      "clean git checkpoint before every wave" from the Wave 4.2c plan;
//   2. runs the wave's AgentLoop against the borrowed tool registry;
//   3. on SUCCESS commits the working tree (`git add -A` + `git commit`);
//   4. on FAILURE rolls back to the wave's checkpoint
//      (WatchdogEngine::rollback_to_checkpoint) and STOPS the queue — later
//      waves are never started. The AgentLoop may already have rolled back;
//      the second rollback is idempotent (same hash).
//
// The per-wave Context is fresh: watchdog counters and conversation history
// never leak across waves.

#ifndef TAIPAN_HARNESS_WAVE_QUEUE_HPP
#define TAIPAN_HARNESS_WAVE_QUEUE_HPP

#include "taipan/harness/builtin_tools.hpp"
#include "taipan/harness/watchdog_plugin.hpp"

#include <functional>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace taipan::llm {
struct HarnessConfig;
} // namespace taipan::llm

namespace taipan::harness {

struct Wave {
    std::string goal;   // the task the AgentLoop receives as its wave goal
};

class WaveQueue {
  public:
    /// `on_step` (resp. `on_watchdog_alert`) receives the per-step progress
    /// (resp. watchdog alert) events emitted on the WAVE's internal Context
    /// bus — the CLI subscribes here because WaveQueue owns the fresh per-wave
    /// Context, so an outer subscription on the caller's Context never sees
    /// them. Both default to a no-op sink; the CLI wires stdout printing.
    WaveQueue(std::string repo_dir, std::vector<Wave> waves,
              std::function<void(const StepCompletedEvent&)> on_step = {},
              std::function<void(const WatchdogAlertEvent&)> on_watchdog_alert = {});

    /// Runs the waves in order. `tools` is a borrowed registry the caller owns
    /// (typically BuiltinToolsPlugin + test tools mounted with workspace_root
    /// == repo_dir). `max_turns` is forwarded to each AgentLoop. `verbose`
    /// mirrors the CLI `--verbose` flag (default false): the per-wave AgentLoop
    /// prints `[step] <tool>(<args preview>) -> ok/error` and
    /// `[architect] escalation hint: ...` to stdout (AGENTS.md §3: stdout
    /// only, no file logs). Returns the per-wave success reports on full
    /// success; the first failure rolls back to that wave's checkpoint and
    /// returns its short abort report.
    [[nodiscard]] auto run(const taipan::llm::HarnessConfig& profiles,
                           ToolExecutorRegistry& tools,
                           int max_turns = 32, bool verbose = false) -> std::expected<std::vector<std::string>, std::string>;

    [[nodiscard]] auto repo_dir() const noexcept -> const std::string& { return repo_dir_; }

  private:
    std::string repo_dir_;
    std::vector<Wave> waves_;
    std::function<void(const StepCompletedEvent&)> on_step_;
    std::function<void(const WatchdogAlertEvent&)> on_watchdog_alert_;
};

} // namespace taipan::harness

#endif // TAIPAN_HARNESS_WAVE_QUEUE_HPP
