// SPDX-License-Identifier: MIT
// libs/harness_core/src/git_utils.cpp — git plumbing for AgentLoop/WaveQueue.
//
// Pure-stdlib TU: shell quoting + popen/system against the real `git` binary.
// INTENTS.md §2 keeps networking out; git executes via the process environment
// exactly like taipan::watchdog does.

#include "taipan/harness/git_utils.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace taipan::harness::git {
namespace {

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

[[nodiscard]] inline auto git_capture(std::string_view repo_dir, std::string_view args) -> std::pair<int, std::string>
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

[[nodiscard]] inline auto git_status(std::string_view repo_dir, std::string_view args) -> int
{
    std::string cmd = git_command(repo_dir, args) + " >/dev/null 2>&1";
    const int st = std::system(cmd.c_str());
    return (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : 127;
}

} // namespace

// The repo "is not empty" when HEAD exists (at least one commit) OR the
// porcelain status itself reports entries (e.g. an untracked file in a
// freshly init'd tree before the first commit). Either way untracked files
// (`?? name`) then change the digest, so WatchdogEngine stops treating work
// on new files as an identical repeated state (false StuckInLoop).
[[nodiscard]] inline auto repo_is_not_empty(std::string_view repo_dir) -> bool
{
    auto [code, out] = git_capture(repo_dir, "rev-parse --quiet HEAD");
    (void)out;
    if (code == 0) return true;
    auto [scode, sout] = git_capture(repo_dir, "status --porcelain");
    (void)scode;
    return !sout.empty();
}

auto diff_text(std::string_view repo_dir) -> std::string
{
    if (repo_dir.empty()) return {};
    auto [code, out] = git_capture(repo_dir, "diff");
    (void)code;
    if (repo_is_not_empty(repo_dir)) {
        auto [scode, sout] = git_capture(repo_dir, "status --porcelain");
        (void)scode;
        if (!sout.empty()) {
            if (!out.empty() && out.back() != '\n') out += '\n';
            out += sout;
        }
    }
    return out;
}

auto commit_all(std::string_view repo_dir, std::string_view message) -> bool
{
    if (repo_dir.empty()) return false;
    if (git_status(repo_dir, "add -A") != 0) return false;
    return git_status(repo_dir, "commit -q -m " + shell_quote(message)) == 0;
}

} // namespace taipan::harness::git