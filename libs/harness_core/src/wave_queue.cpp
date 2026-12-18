// SPDX-License-Identifier: MIT
// libs/harness_core/src/wave_queue.cpp — Wave 4.2c transactional wave queue.
//
// Runs each wave under a git checkpoint: clean HEAD pinned before the wave,
// committed on success, rolled back on failure. The git plumbing delegates to
// WatchdogEngine (checkpoints) and git_utils (commit). No LLM headers in this
// header — only the .cpp pulls taipan::llm + AgentLoop (INTENTS.md §2).

#include "taipan/harness/wave_queue.hpp"

#include "taipan/harness/agent_loop.hpp"
#include "taipan/harness/context.hpp"
#include "taipan/harness/git_utils.hpp"
#include "taipan/harness/watchdog_plugin.hpp"
#include "taipan/llm/provider_config.hpp"
#include "taipan/watchdog/watchdog.hpp"

#include <cstddef>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace taipan::harness {

WaveQueue::WaveQueue(std::string repo_dir, std::vector<Wave> waves,
                     std::function<void(const StepCompletedEvent&)> on_step,
                     std::function<void(const WatchdogAlertEvent&)> on_watchdog_alert)
    : repo_dir_{std::move(repo_dir)}, waves_{std::move(waves)}, on_step_{std::move(on_step)},
      on_watchdog_alert_{std::move(on_watchdog_alert)}
{}

auto WaveQueue::run(const taipan::llm::HarnessConfig& profiles,
                    ToolExecutorRegistry& tools,
                    int max_turns, bool verbose) -> std::expected<std::vector<std::string>, std::string>
{
    std::vector<std::string> reports;
    reports.reserve(waves_.size());

    for (std::size_t i = 0; i < waves_.size(); ++i) {
        const auto& wave = waves_[i];

        // (1) clean git checkpoint before the wave — Wave 4.2c plan step 3.
        auto checkpoint = taipan::watchdog::WatchdogEngine::create_checkpoint(repo_dir_);
        if (!checkpoint) {
            return std::unexpected("wave " + std::to_string(i + 1) + " checkpoint failed: " + checkpoint.error());
        }

        // Fresh microkernel per wave: watchdog counters + history stay per wave.
        Context ctx;
        // Forward the per-wave bus events to the caller's sinks (the CLI prints
        // `[step] <tool_name> ok/error` live). The subscriptions are owned by
        // `ctx` and auto-unsubscribed by ctx.dispose() — they must be installed
        // BEFORE the AgentLoop mounts its plugins (order is irrelevant for the
        // snapshot-semantics bus, but the handlers must exist before run()).
        ctx.subscribe<StepCompletedEvent>([this](const StepCompletedEvent& e) {
            if (on_step_) on_step_(e);
        });
        ctx.subscribe<WatchdogAlertEvent>([this](const WatchdogAlertEvent& e) {
            if (on_watchdog_alert_) on_watchdog_alert_(e);
        });
        ctx.install(std::make_unique<WatchdogPlugin>(repo_dir_));
        // tools is borrowed (the test owns the BuiltinToolsPlugin).
        AgentLoop loop{ctx, tools, AgentLoop::Config{profiles, repo_dir_, max_turns, verbose}};

        // (2) run the wave (AgentLoop handles architect escalation internally;
        // on a stuck-again/no-architect abort it already rolled back).
        auto result = loop.run(wave.goal, *checkpoint);
        ctx.dispose();

        if (!result) {
            // (4) rollback to the wave checkpoint and stop the queue. The
            // loop may have rolled back already — same hash, idempotent.
            (void)taipan::watchdog::WatchdogEngine::rollback_to_checkpoint(repo_dir_, *checkpoint);
            return std::unexpected("wave " + std::to_string(i + 1) + " aborted: " + result.error());
        }

        // (3) success: commit the working tree.
        if (!git::commit_all(repo_dir_, "wave(" + std::to_string(i + 1) + "): " + wave.goal)) {
            (void)taipan::watchdog::WatchdogEngine::rollback_to_checkpoint(repo_dir_, *checkpoint);
            return std::unexpected("wave " + std::to_string(i + 1) + ": git commit failed after success");
        }
        reports.push_back(*std::move(result));
    }
    return reports;
}

} // namespace taipan::harness