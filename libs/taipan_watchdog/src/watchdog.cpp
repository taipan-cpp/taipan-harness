// SPDX-License-Identifier: MIT
// libs/taipan_watchdog/src/watchdog.cpp — WatchdogEngine implementation (Wave 4.2a).
//
// Pure-stdlib TU: FNV-1a hashing, string compression, and git plumbing via
// fork + execvp with an argv array (never /bin/sh, never std::system/popen).
// INTENTS.md §2 — no harness_core/, taipan_llm/ or taipan_mcp/ includes; the
// POSIX surface (posix_spawn/pipe/waitpid) stays inside this TU exactly like
// the old std::system path did.

#include "taipan/watchdog/watchdog.hpp"

#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

// The process environment for posix_spawn: a TU-scope extern (NOT inside the
// anonymous namespace — a namespace-scope extern forks a local symbol whose
// text relocation breaks the PIE link with g++-16/ASan). libc owns `environ`.
extern char** environ;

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

// Run `git` with argv in repo_dir: capture stdout+stderr into out, return the
// git exit code. No shell is involved — repo_dir and every argument ride as
// separate argv elements, so spaces in paths and metacharacters ($(), quotes,
// backticks) in values like commit messages can never break the command or
// inject shell code (external review finding #2).
[[nodiscard]] inline auto run_git_argv(std::string_view repo_dir, const std::vector<std::string>& args,
                                       std::string& out) -> int
{
    out.clear();
    if (repo_dir.empty()) return 127;

    const std::string repo{repo_dir};
    std::vector<char*> argv;
    argv.reserve(3 + args.size());
    argv.push_back(const_cast<char*>("git"));
    argv.push_back(const_cast<char*>("-C"));
    argv.push_back(const_cast<char*>(repo.data()));
    for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    int pipefd[2] = {-1, -1};
    if (::pipe(pipefd) != 0) return 127;
    const auto close_pipe = [&] {
        if (pipefd[0] >= 0) ::close(pipefd[0]);
        if (pipefd[1] >= 0) ::close(pipefd[1]);
    };

    posix_spawn_file_actions_t actions{};
    const int init_rc = ::posix_spawn_file_actions_init(&actions);
    if (init_rc != 0) { close_pipe(); return 127; }
    struct ActionsGuard {
        posix_spawn_file_actions_t* p;
        ~ActionsGuard() noexcept { ::posix_spawn_file_actions_destroy(p); }
    } ag{&actions};
    if (::posix_spawn_file_actions_addclose(&actions, pipefd[0]) != 0 ||
        ::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO) != 0 ||
        ::posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO) != 0 ||
        ::posix_spawn_file_actions_addclose(&actions, pipefd[1]) != 0) {
        close_pipe(); return 127;
    }

    pid_t pid = -1;
    const int spawn_rc =
        ::posix_spawnp(&pid, "git", &actions, nullptr, argv.data(), environ);
    ::close(pipefd[1]);
    pipefd[1] = -1;
    if (spawn_rc != 0) { ::close(pipefd[0]); return 127; }

    std::array<char, 256> buf{};
    for (;;) {
        const auto n = ::read(pipefd[0], buf.data(), buf.size());
        if (n > 0) out.append(buf.data(), static_cast<std::size_t>(n));
        else if (n == 0) break;
        else if (errno != EINTR) break;
    }
    ::close(pipefd[0]);
    pipefd[0] = -1;

    int st = 0;
    if (::waitpid(pid, &st, 0) < 0) return 127;
    return (WIFEXITED(st)) ? WEXITSTATUS(st) : 127;
}

// Run `git` with argv in repo_dir, return exit code (0 == success). No shell.
[[nodiscard]] inline auto run_git_status(std::string_view repo_dir, const std::vector<std::string>& args) -> int
{
    std::string sink;
    return run_git_argv(repo_dir, args, sink);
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
    std::string out;
    const int code = run_git_argv(repo_dir, {"rev-parse", "HEAD"}, out);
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
    if (run_git_status(repo_dir, {"reset", "--hard", std::string{commit_hash}}) != 0)
        return std::unexpected("rollback_to_checkpoint: git reset --hard failed");
    if (run_git_status(repo_dir, {"clean", "-fd"}) != 0)
        return std::unexpected("rollback_to_checkpoint: git clean -fd failed");
    return {};
}

} // namespace taipan::watchdog
