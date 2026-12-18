// SPDX-License-Identifier: MIT
// libs/taipan_watchdog — "Digital Shepherd" watchdog engine (Wave 4.2a).
//
// `WatchdogEngine` detects repeated identical failure states
// (`record_step(error_text, git_diff)`) and manages git checkpoints of a
// working tree (`create_checkpoint`, `rollback_to_checkpoint`).
//
// INTENTS.md §2 isolation: this header depends ONLY on the C++26 standard
// library (no harness_core/, taipan_llm/ or taipan_mcp/ headers). The git
// plumbing runs through the process environment (std::system / std::popen),
// so no networking or filesystem library is required beyond <filesystem> in
// the consumer — the engine itself is pure stdlib.

#ifndef TAIPAN_WATCHDOG_WATCHDOG_HPP
#define TAIPAN_WATCHDOG_WATCHDOG_HPP

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace taipan::watchdog {

// Watchdog verdict for one recorded step.
enum class WatchdogStatus : std::uint8_t { Ok, StuckInLoop };

// Outcome of one `record_step` call. `summary` is the compressed digest: it is
// empty for `Ok` and non-empty (human-readable, truncated) for `StuckInLoop`.
struct WatchdogReport {
    WatchdogStatus status{WatchdogStatus::Ok};
    std::string summary;
};

// --- repeat detector ----------------------------------------------------------
// State = (hash(error_text), hash(git_diff)). Every identical consecutive step
// bumps the repeat counter; reaching the active threshold without any state
// change fires `StuckInLoop` with a compressed summary (truncated error text +
// FNV-1a hashes of error and diff). Any state change resets the counter and
// returns `Ok`. Firing starts a fresh cycle, so a persistently stuck caller
// gets `StuckInLoop` once per threshold identical steps.
//
// The active threshold is split by the error_text of the current step:
//   * error_text non-empty (the agent repeats the SAME failure) -> `error_threshold`,
//     default 3 repeats;
//   * error_text empty (read-only steps: compile, run a binary, status check —
//     commands that do not change `diff_hash`) -> `success_threshold`, default 6
//     consecutive steps, so the agent can compile, run and verify code without a
//     false rollback. The two thresholds are independent constructor arguments.

class WatchdogEngine {
  public:
    explicit WatchdogEngine(std::size_t error_threshold = 3, std::size_t success_threshold = 6) noexcept;

    // Record one step. Returns Ok while the (error, diff) state has not repeated
    // the active threshold times consecutively: `error_threshold` when error_text
    // is non-empty, `success_threshold` when it is empty (read-only steps).
    // StuckInLoop with a compressed summary once the active threshold is hit.
    // State change resets the counter.
    [[nodiscard]] auto record_step(std::string_view error_text, std::string_view git_diff) -> WatchdogReport;

    [[nodiscard]] auto error_threshold() const noexcept -> std::size_t;
    [[nodiscard]] auto success_threshold() const noexcept -> std::size_t;
    [[nodiscard]] auto repeat_count() const noexcept -> std::size_t;
    void reset() noexcept;

    // --- git checkpoint management --------------------------------------------
    // `repo_dir` must be an existing git working tree. Both operations run the
    // real `git` binary through the shell: create_checkpoint captures HEAD;
    // rollback_to_checkpoint runs `git reset --hard <hash>` followed by
    // `git clean -fd` (untracked files removed, working tree restored).

    [[nodiscard]] static auto create_checkpoint(std::string_view repo_dir) -> std::expected<std::string, std::string>;
    [[nodiscard]] static auto rollback_to_checkpoint(std::string_view repo_dir, std::string_view commit_hash)
        -> std::expected<void, std::string>;

  private:
    // Active repeat limit for the current step: the tight `error_threshold_`
    // when error_text is non-empty, the loose `success_threshold_` for
    // empty-error read-only steps (compile / run / status — no diff change).
    [[nodiscard]] auto active_threshold(std::string_view error_text) const noexcept -> std::size_t;
    [[nodiscard]] static auto hash_state(std::string_view text) noexcept -> std::uint64_t;
    [[nodiscard]] static auto compress_summary(std::string_view error_text, std::uint64_t error_hash,
                                               std::uint64_t diff_hash, std::size_t repeats) -> std::string;

    std::size_t error_threshold_;
    std::size_t success_threshold_;
    std::size_t repeat_count_{0};
    std::uint64_t last_error_hash_{0};
    std::uint64_t last_diff_hash_{0};
    std::string last_error_text_;
};

} // namespace taipan::watchdog

#endif // TAIPAN_WATCHDOG_WATCHDOG_HPP