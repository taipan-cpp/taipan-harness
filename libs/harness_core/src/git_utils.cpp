// SPDX-License-Identifier: MIT
// libs/harness_core/src/git_utils.cpp — git plumbing for AgentLoop/WaveQueue (Wave 4.2c).
//
// Pure-stdlib TU: git runs via posix_spawn with an argv array — never /bin/sh,
// never std::system/std::popen — so repo_dir paths with spaces and
// metacharacters ($(), quotes, backticks) in commit messages ride as separate
// argv elements and can never break the command or inject shell code
// (external review finding #2). The POSIX surface stays inside this TU.

#include "taipan/harness/git_utils.hpp"

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

// The process environment for posix_spawn: a TU-scope extern (NOT inside the
// anonymous namespace — a namespace-scope extern forks a local symbol whose
// text relocation breaks the PIE link with g++-16/ASan). libc owns `environ`.
extern char** environ;

namespace taipan::harness::git {
namespace {

// Run `git` with argv in repo_dir: capture stdout+stderr into out, return the
// git exit code. No shell is involved — repo_dir and every argument are
// separate argv elements (`git -C <repo_dir> <args...>` verbatim).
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

} // namespace

// The repo "is not empty" when HEAD exists (at least one commit) OR the
// porcelain status itself reports entries (e.g. an untracked file in a
// freshly init'd tree before the first commit). Either way untracked files
// (`?? name`) then change the digest, so WatchdogEngine stops treating work
// on new files as an identical repeated state (false StuckInLoop).
[[nodiscard]] auto repo_is_not_empty(std::string_view repo_dir) -> bool
{
    std::string out;
    if (run_git_argv(repo_dir, {"rev-parse", "--quiet", "HEAD"}, out) == 0) return true;
    std::string sout;
    (void)run_git_argv(repo_dir, {"status", "--porcelain"}, sout);
    return !sout.empty();
}

auto diff_text(std::string_view repo_dir) -> std::string
{
    if (repo_dir.empty()) return {};
    std::string out;
    (void)run_git_argv(repo_dir, {"diff"}, out);
    if (repo_is_not_empty(repo_dir)) {
        std::string sout;
        (void)run_git_argv(repo_dir, {"status", "--porcelain"}, sout);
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
    if (run_git_status(repo_dir, {"add", "-A"}) != 0) return false;
    // The message rides as its own argv element: spaces, $(), quotes and
    // backticks inside it are never interpreted by a shell (there is none).
    return run_git_status(repo_dir, {"commit", "-q", "-m", std::string{message}}) == 0;
}

} // namespace taipan::harness::git
