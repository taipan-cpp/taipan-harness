// SPDX-License-Identifier: MIT
// libs/taipan_watchdog/src/watchdog.cpp — WatchdogEngine implementation.
//
// Pure-stdlib TU: FNV-1a hashing, string compression, and git plumbing via
// std::popen / std::system. INTENTS.md §2 — no harness_core/, taipan_llm/ or
// taipan_mcp/ includes.

#include "taipan/watchdog/watchdog.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <utility>

namespace taipan::watchdog {
namespace {

[[nodiscard]] inline auto to_hex(std::uint64_t v) noexcept -> std::string
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[i] = digits[v & 0xF];
        v >>= 4;
    }
    return out;
}

// Minimal single-quote shell wrapper: ' -> '\'' . Paths in tests are simple,
// but the wrapper keeps create_checkpoint/rollback safe for arbitrary dirs.
[[nodiscard]] inline auto shell_quote(std::string_view s) -> std::string
{
    std::string out;
    out.reserve(s.size() + 8);
    out += '\'';
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += '\'';
    return out;
}

[[nodiscard]] inline auto git_command(std::string_view repo_dir, std::string_view args) -> std::string
{
    return "git -C " + shell_quote(repo_dir) + ' ' + std::string{args};
}

// Run `git` for `args` in repo_dir, capture stdout, return {exit_code, output}.
[[nodiscard]] inline auto run_git_capture(std::string_view repo_dir, std::string_view args) -> std::pair<int, std::string>
{
    std::string cmd = git_command(repo_dir, args) + " 2>/dev/null";
    std::string out;
    std::array<char, 256> buf{};
    errno = 0;
    if (FILE* f = ::popen(cmd.c_str(), "r"); f) {
        while (int n = static_cast<int>(std::fread(buf.data(), 1, buf.size(), f))) out.append(buf.data(), n);
        const int st = ::pclose(f);
        const int code = (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : 127;
        return {code, out};
    }
    return {127, {}};
}

// Run `git` for `args` in repo_dir, return exit code (0 == success).
[[nodiscard]] inline auto run_git_status(std::string_view repo_dir, std::string_view args) -> int
{
    std::string cmd = git_command(repo_dir, args) + " >/dev/null 2>&1";
    const int st = std::system(cmd.c_str());
    return (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : 127;
}

// Trim trailing whitespace (rev-parse HEAD output ends in "\n").
[[nodiscard]] inline auto trim_right(std::string_view s) noexcept -> std::string_view
{
    const auto last = s.find_last_not_of(" \t\r\n");
    if (last == std::string_view::npos) return {};
    return s.substr(0, last + 1);
}

} // namespace

WatchdogEngine::WatchdogEngine(std::size_t error_threshold, std::size_t success_threshold) noexcept
    : error_threshold_{error_threshold}, success_threshold_{success_threshold}
{}

auto WatchdogEngine::active_threshold(std::string_view error_text) const noexcept -> std::size_t
{
    // A non-empty error_text means the agent repeats the same failure -> the
    // tight default-3 bark. An empty error_text means read-only progress
    // (compile / run / status check that leaves diff_hash alone) -> the loose
    // default-6 allowance, so a compile-run-verify cycle never false-rolls-back.
    return error_text.empty() ? success_threshold_ : error_threshold_;
}

auto WatchdogEngine::hash_state(std::string_view text) noexcept -> std::uint64_t
{
    // FNV-1a 64-bit: deterministic, header-free, collision-averse for the
    // short error/diff texts the watchdog compares.
    std::uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : text) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

auto WatchdogEngine::compress_summary(std::string_view error_text, std::uint64_t error_hash,
                                      std::uint64_t diff_hash, std::size_t repeats) -> std::string
{
    // Compressed digest: truncated error text (never the full diff on disk) +
    // the two state hashes. Capped at ~200 bytes so a giant diff never lands
    // in the report (INTENTS §3: no oversized logs).
    std::string out = "StuckInLoop: repeats=" + std::to_string(repeats) + " err_hash=" + to_hex(error_hash) +
                      " diff_hash=" + to_hex(diff_hash) + " error=\"";
    constexpr std::size_t max_error = 96;
    if (error_text.size() > max_error) {
        out.append(error_text.data(), max_error);
        out += "...[truncated]";
    } else {
        out.append(error_text.data(), error_text.size());
    }
    out += '"';
    return out;
}

auto WatchdogEngine::record_step(std::string_view error_text, std::string_view git_diff) -> WatchdogReport
{
    const std::uint64_t eh = hash_state(error_text);
    const std::uint64_t dh = hash_state(git_diff);
    const std::size_t active = active_threshold(error_text);

    if (eh == last_error_hash_ && dh == last_diff_hash_) {
        if (++repeat_count_ >= active) {
            // Fire once per cycle: reset so the next identical step starts a
            // fresh counter (a shepherd barks again, it does not howl forever).
            const std::size_t fired = repeat_count_;
            repeat_count_ = 0;
            return {WatchdogStatus::StuckInLoop,
                    compress_summary(last_error_text_, eh, dh, fired)};
        }
        return {WatchdogStatus::Ok, {}};
    }

    // State changed (or first step ever): reset the counter, adopt new state.
    last_error_hash_ = eh;
    last_diff_hash_ = dh;
    last_error_text_ = std::string{error_text};
    repeat_count_ = 1;
    return {WatchdogStatus::Ok, {}};
}

auto WatchdogEngine::error_threshold() const noexcept -> std::size_t { return error_threshold_; }
auto WatchdogEngine::success_threshold() const noexcept -> std::size_t { return success_threshold_; }
auto WatchdogEngine::repeat_count() const noexcept -> std::size_t { return repeat_count_; }

void WatchdogEngine::reset() noexcept
{
    repeat_count_ = 0;
    last_error_hash_ = 0;
    last_diff_hash_ = 0;
    last_error_text_.clear();
}

auto WatchdogEngine::create_checkpoint(std::string_view repo_dir) -> std::expected<std::string, std::string>
{
    if (repo_dir.empty()) return std::unexpected("create_checkpoint: repo_dir is empty");
    auto [code, out] = run_git_capture(repo_dir, "rev-parse HEAD");
    if (code != 0 || out.empty()) return std::unexpected("create_checkpoint: git rev-parse HEAD failed (code " +
                                                          std::to_string(code) + ")");
    auto hash = trim_right(out);
    if (hash.size() < 7) return std::unexpected("create_checkpoint: unexpected HEAD hash: " + std::string{hash});
    return std::string{hash};
}

auto WatchdogEngine::rollback_to_checkpoint(std::string_view repo_dir, std::string_view commit_hash)
    -> std::expected<void, std::string>
{
    if (repo_dir.empty()) return std::unexpected("rollback_to_checkpoint: repo_dir is empty");
    if (commit_hash.empty()) return std::unexpected("rollback_to_checkpoint: commit_hash is empty");
    if (run_git_status(repo_dir, "reset --hard " + std::string{commit_hash}) != 0)
        return std::unexpected("rollback_to_checkpoint: git reset --hard failed");
    if (run_git_status(repo_dir, "clean -fd") != 0)
        return std::unexpected("rollback_to_checkpoint: git clean -fd failed");
    return {};
}

} // namespace taipan::watchdog