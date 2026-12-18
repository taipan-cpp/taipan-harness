// SPDX-License-Identifier: MIT
// libs/harness_core/src/agent_loop.cpp — Wave 4.2c dual-LLM agent loop.
//
// Fail-Fast discipline (ROADMAP Wave 4.1 §3 kept by Wave 4.2c): a malformed
// tool_call (arguments_json is not one complete JSON value after the stream
// ends) NEVER reaches the tool — the diagnostics go straight back to the
// worker model as a user message and the loop continues.
//
// Watchdog escalation (Wave 4.2c): identical consecutive error steps trip the
// WatchdogPlugin (default threshold 3). The plugin emits WatchdogAlertEvent on
// the bus; this loop either escalates once to the `architect` profile with a
// compressed dump (wave goal + last git diff + error text) and keeps the wave
// alive, or — no architect configured, or the loop is stuck AGAIN after the
// hint — rolls back to the wave checkpoint and aborts with a short report.
//
// Transport: taipan::llm (blocking post_stream with one timeout budget per
// request — INTENTS.md §2.2, no blocking call without a timeout).

#include "taipan/harness/agent_loop.hpp"

#include "taipan/harness/git_utils.hpp"
#include "taipan/harness/watchdog_plugin.hpp"

#include "taipan/llm/provider_config.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace taipan::harness {
namespace {

[[nodiscard]] auto load_instruction_file(const std::filesystem::path& p) -> std::string
{
    // Bounded read (INTENTS.md §3: no oversized logs) — 64 KiB per instruction
    // file is plenty for AGENTS.md / INTENTS.md and caps runaway repos.
    constexpr std::size_t kMaxBytes = 64UL << 10;
    std::ifstream in{p, std::ios::binary};
    if (!in) return {};
    std::string out;
    out.reserve(4096);
    char buf[4096];
    while (in && out.size() < kMaxBytes) {
        in.read(buf, static_cast<std::streamsize>(std::min(sizeof(buf), kMaxBytes - out.size())));
        out.append(buf, static_cast<std::size_t>(in.gcount()));
    }
    if (out.size() > kMaxBytes) out.resize(kMaxBytes);
    return out;
}

} // namespace

AgentLoop::AgentLoop(Context& ctx, ToolExecutorRegistry& tools, Config cfg)
    : ctx_{ctx}, tools_{tools}, cfg_{std::move(cfg)}
{
    // The alert subscription lives on the context bus for the loop's lifetime
    // (the context outlives the AgentLoop in every caller — WaveQueue builds a
    // fresh context per wave; the tests dispose after the loop is destroyed).
    ctx_.subscribe<WatchdogAlertEvent>([this](const WatchdogAlertEvent& e) {
        ++alert_count_;
        last_alert_ = e;
    });
}

AgentLoop::~AgentLoop() = default;

auto AgentLoop::system_message(std::string_view goal) const -> std::string
{
    const auto root = std::filesystem::path{cfg_.repo_dir};
    const auto agents = load_instruction_file(root / "AGENTS.md");
    const auto intents = load_instruction_file(root / "INTENTS.md");

    std::string out;
    out.reserve(agents.size() + intents.size() + tools_text().size() + 512);
    out += "Project instructions (AGENTS.md):\n";
    out += agents.empty() ? "(no AGENTS.md found in the project root)" : agents;
    out += "\n\nProject intents (INTENTS.md):\n";
    out += intents.empty() ? "(no INTENTS.md found in the project root)" : intents;
    out += "\n\nAvailable tools (name: inputSchema JSON):\n";
    out += tools_text();
    out += "\nCall a tool by returning a tool_call; otherwise answer the user with the wave report.";
    return out;
}

auto AgentLoop::tools_text() const -> std::string
{
    std::string out;
    for (const auto& tool : tools_.tools()) {
        out += "- " + tool.name + ": " + (tool.input_schema.empty() ? "{}" : tool.input_schema) + "\n";
    }
    return out;
}

auto AgentLoop::tools_json() const -> std::string
{
    // OpenAI Function Calling schema: one "function" entry per registered
    // tool, sent verbatim as the `tools` array (plus `tool_choice:"auto"`
    // inside post_stream). Empty input_schema serializes as `{}` (same rule
    // as tools_text); the description field is optional.
    std::string out;
    out += '[';
    bool first = true;
    for (const auto& tool : tools_.tools()) {
        if (!first) out += ','; first = false;
        out += "{\"type\":\"function\",\"function\":{\"name\":";
        out += taipan::llm::escape_json_string(tool.name);
        out += ",\"description\":";
        // GigaChat / Cloud.ru gateways reject a tools entry whose
        // "description" is empty (HTTP 422): fall back to the tool name.
        out += taipan::llm::escape_json_string(tool.description.empty() ? tool.name : tool.description);
        out += ",\"parameters\":";
        // "parameters" must be a valid JSON object (GigaChat / Cloud.ru 422
        // compliance); an empty schema becomes {"type":"object","properties":{}}.
        out += tool.input_schema.empty() ? R"({"type":"object","properties":{}})" : tool.input_schema;
        out += "}}";
    }
    out += ']';
    return out;
}

auto AgentLoop::messages_json() const -> std::string
{
    return taipan::llm::chat_messages_json(history_);
}

auto AgentLoop::post_worker(std::string_view messages_json) -> taipan::llm::LlmResult
{
    // One timeout budget per request (INTENTS.md §2.2). on_token is empty:
    // Wave 4.2c consumes the accumulated assistant message, not the tokens.
    // The registered tools ride the same request as the OpenAI `tools`
    // array + `"tool_choice":"auto"` (Wave 4.4 Function Calling).
    return client_.post_stream(cfg_.profiles.worker, messages_json, {}, tools_json());
}

auto AgentLoop::post_architect(std::string_view user_text) -> std::expected<std::string, std::string>
{
    if (!cfg_.profiles.architect) return std::unexpected("no architect profile configured");
    const std::vector<taipan::llm::ChatMessage> msgs{{{"user", std::string{user_text}}}};
    auto res = client_.post_stream(*cfg_.profiles.architect, taipan::llm::chat_messages_json(msgs), {});
    if (res.http_status != 200 || !res.error_text.empty()) {
        return std::unexpected("architect: " + res.error_text);
    }
    if (res.tool_calls_malformed) return std::unexpected("architect: malformed tool call in reply");
    return res.assistant.content;
}

auto AgentLoop::git_diff() const -> std::string
{
    return git::diff_text(cfg_.repo_dir);
}

void AgentLoop::record_step(std::string_view tool_name, std::string_view arguments_json, std::string_view error_text)
{
    // Empty error_text == progress: the hash changes and the watchdog counter
    // resets (taipan::watchdog semantics). The diff rides the event so the
    // plugin and the escalation dump see the same working-tree state.
    ctx_.bus().emit(StepCompletedEvent{std::string{error_text}, git_diff(), std::string{tool_name}, wave_goal_,
                                     std::string{arguments_json}});
}

auto AgentLoop::tool_result_json(std::string_view result_json, bool ok) const -> std::string
{
    // GigaChat / Cloud.ru 422 compliance: the "tool" message content is always
    // a valid JSON object string (never a bare string / null). The optional
    // `note` field (duplicate-call warning) is appended by run() as an extra
    // object member — the content stays one complete JSON object.
    const char* const key = ok ? "result" : "error";
    std::string out;
    out.reserve(32 + result_json.size());
    out += "{\"";
    out += key;
    out += "\":";
    out += result_json;
    out += '}';
    return out;
}

auto AgentLoop::handle_alerts() -> std::expected<void, std::string>
{
    while (alert_count_ > 0) {
        --alert_count_;
        const auto& a = last_alert_;
        const bool no_architect = !cfg_.profiles.architect.has_value();

        // No architect, or the wave is stuck AGAIN after the one hint: the
        // safe path is the git checkpoint rollback + a short abort report.
        if (no_architect || escalated_once_) {
            const auto rb = taipan::watchdog::WatchdogEngine::rollback_to_checkpoint(cfg_.repo_dir, checkpoint_hash_);
            if (!rb) {
                return std::unexpected("watchdog abort: " + a.summary + "; rollback failed: " + rb.error());
            }
            return std::unexpected("watchdog abort: " + a.summary + "; rolled back to " + std::string{checkpoint_hash_});
        }

        // First alert with an architect configured: one compressed-dump
        // escalation, then keep the worker loop alive (Wave 4.2c plan).
        escalated_once_ = true;
        const std::string dump = "WATCHDOG ESCALATION for wave: " + a.wave_goal +
                                 "\nlast git diff:\n" + a.git_diff +
                                 "\nerror text:\n" + a.error_text +
                                 "\nGive the worker one short corrective hint.";
        auto hint = post_architect(dump);
        if (!hint) {
            // Architect unreachable: do NOT keep looping — rollback and stop.
            const auto rb = taipan::watchdog::WatchdogEngine::rollback_to_checkpoint(cfg_.repo_dir, checkpoint_hash_);
            if (!rb) {
                return std::unexpected("watchdog abort: " + a.summary + "; architect unreachable: " + hint.error());
            }
            return std::unexpected("watchdog abort: " + a.summary + "; architect unreachable: " + hint.error() +
                                   "; rolled back to " + std::string{checkpoint_hash_});
        }
        // The hint re-enters the worker conversation verbatim (compressed).
        if (cfg_.verbose) {
            // AGENTS.md §3: stdout only, no file logs; each progress line lands
            // in the terminal immediately. 200 characters preview cap.
            std::cout << "[architect] escalation hint: " << hint->substr(0, 200) << '\n';
            std::fflush(stdout);
        }
        history_.push_back(taipan::llm::ChatMessage{"user", "ARCHITECT HINT (watchdog digest: " + a.summary + "): " + *hint});
    }
    return {};
}

auto AgentLoop::run(std::string_view goal, std::string_view checkpoint_hash) -> std::expected<std::string, std::string>
{
    wave_goal_ = std::string{goal};
    checkpoint_hash_ = std::string{checkpoint_hash};
    alert_count_ = 0;
    escalated_once_ = false;
    last_alert_ = {};
    history_.clear();

    // GigaChat / Cloud.ru foundation-models shim validates `role` strictly and
    // 422s the OpenAI `system` role on the FIRST request (only user/assistant/
    // tool survive the converter) — the instruction context rides verbatim as
    // the leading `user` message so the wire body never carries `role:"system"`.
    history_.push_back(taipan::llm::ChatMessage{"user", system_message(goal)});
    history_.push_back(taipan::llm::ChatMessage{"user", std::string{"Wave goal: "} + std::string{goal}});

    for (int turn = 0; turn < cfg_.max_turns; ++turn) {
        auto res = post_worker(messages_json());
        if (res.http_status != 200 || !res.error_text.empty()) {
            return std::unexpected("llm transport error: " + res.error_text);
        }

        // Fail-Fast gate (Wave 4.1 §3, kept by 4.2c): a malformed tool_call
        // never reaches the tool — the model gets the diagnostics and retries.
        bool malformed = res.tool_calls_malformed;
        for (const auto& tc : res.assistant.tool_calls) {
            if (tc.malformed_json) malformed = true;
        }
        if (malformed) {
            std::string diag;
            for (const auto& tc : res.assistant.tool_calls) {
                if (tc.malformed_json) {
                    diag += "tool_call " + tc.name + " arguments " + tc.arguments_json +
                            ": malformed JSON — the Fail-Fast parser rejected the arguments "
                            "(do NOT call the tool; fix the JSON and retry).\n";
                }
            }
            if (diag.empty()) {
                diag = "the last tool_call arguments failed Fail-Fast JSON validation "
                       "(malformed JSON); fix the arguments JSON and retry the call.";
            }
            history_.push_back(taipan::llm::ChatMessage{"user", "TOOL ERROR: " + diag});
            continue;
        }

        // Persist the assistant turn in history_ even when content is empty but
        // tool_calls are present: cloud providers (GigaChat / Cloud.ru) require
        // the "assistant" message carrying "tool_calls" to precede the "tool"
        // result, otherwise the second step errors with
        // "converting tool message: function not found".
        if (!res.assistant.content.empty() || !res.assistant.tool_calls.empty()) {
            std::string tc_json;
            if (!res.assistant.tool_calls.empty()) {
                tc_json += '[';
                bool first_tc = true;
                for (const auto& tc : res.assistant.tool_calls) {
                    if (!first_tc) tc_json += ','; first_tc = false;
                    tc_json += "{\"id\":";
                    tc_json += taipan::llm::escape_json_string(tc.id);
                    tc_json += ",\"type\":\"function\",\"function\":{\"name\":";
                    tc_json += taipan::llm::escape_json_string(tc.name);
                    tc_json += ",\"arguments\":";
                    tc_json += taipan::llm::escape_json_string(tc.arguments_json);
                    tc_json += "}}";
                }
                tc_json += ']';
            }
            history_.push_back(taipan::llm::ChatMessage{.role = "assistant", .content = res.assistant.content,
                                                        .tool_calls_json = std::move(tc_json)});
        }
        if (res.assistant.tool_calls.empty()) {
            // No tool calls — the wave's report is the assistant content.
            return res.assistant.content;
        }

        for (const auto& tc : res.assistant.tool_calls) {
            // A tool call without an id cannot be correlated by the gateway
            // (a bare `"tool_call_id":""` is a 422 on strict OpenAI / GigaChat
            // converters); Fail-Fast already flagged it — skip the tool turn.
            if (tc.id.empty()) continue;
            // Loop prevention (Wave 4.4 guard): the pure shared counter decides
            // whether this exact call (same name + same arguments_json) is the
            // 2nd or 3rd consecutive repeat — the tool result JSON then carries
            // the "do not repeat" note. Any divergent call resets the counter;
            // a 4th identical repeat leaves the case to the watchdog.
            const auto [repeat_count, duplicate_note] =
                detail::count_consecutive_duplicate(prev_tool_name_, prev_tool_args_, prev_repeat_count_, tc.name,
                                                    tc.arguments_json);
            prev_tool_name_ = tc.name;
            prev_tool_args_ = tc.arguments_json;
            prev_repeat_count_ = repeat_count;

            auto r = tools_.call(tc.name, tc.arguments_json);
            // GigaChat / Cloud.ru 422 compliance: the "tool" message content
            // must be a valid JSON object string ({"result":...} / {"error":...}),
            // never a bare string and never the JSON null literal — the gateway
            // parses the content value on the second step of a multi-turn
            // tool conversation ("converting tool message: function not found").
            std::string tool_content;
            if (!r) {
                record_step(tc.name, tc.arguments_json, r.error());
                tool_content = tool_result_json(taipan::llm::escape_json_string(r.error()), /*ok=*/false);
                if (duplicate_note) {
                    tool_content.resize(tool_content.size() - 1);
                    tool_content += ",\"note\":";
                    tool_content += taipan::llm::escape_json_string(
                        "This exact tool call with identical arguments was already executed. Do not repeat it; "
                        "proceed to the next step or provide the final wave summary.");
                    tool_content += '}';
                }
            } else {
                record_step(tc.name, tc.arguments_json, "");
                tool_content = tool_result_json(taipan::llm::escape_json_string(r.value()), /*ok=*/true);
                if (duplicate_note) {
                    tool_content.resize(tool_content.size() - 1);
                    tool_content += ",\"note\":";
                    tool_content += taipan::llm::escape_json_string(
                        "This exact tool call with identical arguments was already executed. Do not repeat it; "
                        "proceed to the next step or provide the final wave summary.");
                    tool_content += '}';
                }
            }
            // Both correlation fields ride on the tool role: "tool_call_id"
            // (OpenAI chat completions) and "name" (GigaChat / Cloud.ru
            // function name). Empty values are never serialized (422 risk).
            history_.push_back(taipan::llm::ChatMessage{.role = "tool", .content = std::move(tool_content),
                                                        .tool_call_id = tc.id, .name = tc.name});
            // An alert may have fired during record_step (synchronous bus):
            // escalate once, or rollback + abort the wave.
            if (auto h = handle_alerts(); !h) return std::unexpected(h.error());
        }
    }
    return std::unexpected("max turns reached (" + std::to_string(cfg_.max_turns) + ")");
}

} // namespace taipan::harness
