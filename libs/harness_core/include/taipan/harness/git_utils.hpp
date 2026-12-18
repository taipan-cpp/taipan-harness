// SPDX-License-Identifier: MIT
// libs/harness_core — tiny git plumbing helpers (Wave 4.2c).
//
// `diff_text` captures the working-tree `git diff` for the watchdog step
// digest; `commit_all` is what WaveQueue runs after a successful wave. Both
// shell out to the real `git` binary (the same discipline taipan::watchdog
// uses); the POSIX surface stays inside this TU.

#ifndef TAIPAN_HARNESS_GIT_UTILS_HPP
#define TAIPAN_HARNESS_GIT_UTILS_HPP

#include <string>
#include <string_view>

namespace taipan::harness::git {

// Captures stdout of `git -C repo_dir diff` for the watchdog step digest;
// when the repository is not empty (HEAD exists or the porcelain status has
// entries) the `git status --porcelain` output is appended, so creating or
// changing untracked files changes the digest and WatchdogEngine does not
// mistake work on new files for a loop (StuckInLoop with error=""). Empty
// when clean or when git is unavailable — never a giant log: the digest is
// capped by the watchdog.
[[nodiscard]] auto diff_text(std::string_view repo_dir) -> std::string;

// `git add -A` + `git commit -q -m message`. True on a successful commit.
[[nodiscard]] auto commit_all(std::string_view repo_dir, std::string_view message) -> bool;

} // namespace taipan::harness::git

#endif // TAIPAN_HARNESS_GIT_UTILS_HPP