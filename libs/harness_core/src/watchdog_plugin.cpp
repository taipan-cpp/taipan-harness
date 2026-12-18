// SPDX-License-Identifier: MIT
// libs/harness_core/src/watchdog_plugin.cpp — Wave 4.2c "Digital Shepherd" plugin.
//
// INTENTS.md §2 isolation: this TU combines taipan::harness (microkernel) and
// taipan::watchdog (autonomous engine) — the ONLY layer allowed to do so. No
// taipan::llm / taipan::mcp headers enter this TU. Reflection-free (the
// -freflection rung stays in src/builtin_tools.cpp).

#include "taipan/harness/watchdog_plugin.hpp"

#include "taipan/harness/context.hpp"

#include <string>
#include <string_view>

namespace taipan::harness {

WatchdogPlugin::WatchdogPlugin(std::string repo_dir, std::size_t error_threshold, std::size_t success_threshold)
    : repo_dir_{std::move(repo_dir)}, engine_{error_threshold, success_threshold}
{}

void WatchdogPlugin::on_mount(Context& ctx)
{
    // The agent loop emits StepCompletedEvent after every tool step. The
    // engine counts identical consecutive (error_text, git_diff) states;
    // a different state (progress) resets the counter — the shepherd barks
    // only when the wave is genuinely stuck in a loop. On StuckInLoop the
    // policy decision (architect escalation vs git rollback) is made by the
    // AgentLoop, which listens for WatchdogAlertEvent on the same bus.
    ctx.subscribe<StepCompletedEvent>([this, &ctx](const StepCompletedEvent& e) {
        const auto report = engine_.record_step(e.error_text, e.git_diff);
        if (report.status == taipan::watchdog::WatchdogStatus::StuckInLoop) {
            // The summary is the compressed digest — never the full diff.
            ctx.bus().emit(WatchdogAlertEvent{report.summary, e.error_text, e.git_diff, e.wave_goal});
        }
    });
}

} // namespace taipan::harness