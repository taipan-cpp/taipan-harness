// SPDX-License-Identifier: MIT
// libs/taipan_watchdog/tests/test_watchdog.cpp — Wave 4.2a unit tests.
//
// Covers:
//   * repeat detector fires WatchdogStatus::StuckInLoop on 3 identical
//     consecutive (error_text, git_diff) steps (default threshold 3), with a
//     non-empty compressed summary;
//   * counter resets on progress (changed error text OR changed diff) — the
//     next identical triple no longer fires on the old counter;
//   * custom threshold and explicit reset();
//   * create_checkpoint() returns HEAD of a throwaway temp git repo;
//   * rollback_to_checkpoint() restores a tracked file (git reset --hard) and
//     removes untracked files (git clean -fd), and rejects a bogus hash.

#include "taipan/watchdog/watchdog.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <gtest/gtest.h>

using namespace taipan::watchdog;
namespace fs = std::filesystem;

// --- helpers: tiny git runner (tests own the POSIX surface) -------------------

[[nodiscard]] static auto git_capture(const fs::path& repo, std::string_view args) -> std::pair<int, std::string>
{
    std::string cmd = "git -C '" + repo.string() + "' " + std::string{args} + " 2>/dev/null";
    std::string out;
    std::array<char, 256> buf{};
    if (FILE* f = ::popen(cmd.c_str(), "r"); f) {
        while (int n = static_cast<int>(std::fread(buf.data(), 1, buf.size(), f))) out.append(buf.data(), n);
        const int st = ::pclose(f);
        return {(st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : 127, out};
    }
    return {127, {}};
}

[[nodiscard]] static auto git_status(const fs::path& repo, std::string_view args) -> int
{
    std::string cmd = "git -C '" + repo.string() + "' " + std::string{args} + " >/dev/null 2>&1";
    const int st = std::system(cmd.c_str());
    return (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : 127;
}

[[nodiscard]] static auto make_temp_repo() -> fs::path
{
    const fs::path repo = fs::temp_directory_path() / ("taipan_watchdog_test_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(repo, ec);
    fs::create_directories(repo, ec);
    if (git_status(repo, "init -q") != 0) throw std::runtime_error("git init failed");
    git_status(repo, "config user.name test");
    git_status(repo, "config user.email test@example.com");
    return repo;
}

static void write_file(const fs::path& repo, std::string_view name, std::string_view content)
{
    std::ofstream{repo / name} << content;
}

[[nodiscard]] static auto read_file(const fs::path& repo, std::string_view name) -> std::string
{
    std::ifstream in{repo / name};
    std::string out;
    in >> out;
    return out;
}

static void commit_all(const fs::path& repo, std::string_view message)
{
    if (git_status(repo, "add -A") != 0) throw std::runtime_error("git add failed");
    if (git_status(repo, "commit -q -m " + std::string{message}) != 0) throw std::runtime_error("git commit failed");
}

[[nodiscard]] static auto head_hash(const fs::path& repo) -> std::string
{
    auto [code, out] = git_capture(repo, "rev-parse HEAD");
    if (code != 0) return {};
    const auto last = out.find_last_not_of(" \t\r\n");
    if (last == std::string::npos) return {};
    return out.substr(0, last + 1);
}

// --- 1. repeat detector: 3 identical steps fire StuckInLoop -------------------

TEST(WatchdogRepeatDetector, ThreeIdenticalRepeatsFireStuckInLoop)
{
    WatchdogEngine wd;

    const auto r1 = wd.record_step("connection refused", "diff: abc");
    const auto r2 = wd.record_step("connection refused", "diff: abc");
    const auto r3 = wd.record_step("connection refused", "diff: abc");

    EXPECT_EQ(r1.status, WatchdogStatus::Ok);
    EXPECT_EQ(r2.status, WatchdogStatus::Ok);
    EXPECT_EQ(r3.status, WatchdogStatus::StuckInLoop);
    EXPECT_FALSE(r3.summary.empty());
    EXPECT_NE(r3.summary.find("StuckInLoop"), std::string::npos);
    EXPECT_NE(r3.summary.find("connection refused"), std::string::npos);
    EXPECT_EQ(wd.repeat_count(), 0u);   // fresh cycle after firing
}

TEST(WatchdogRepeatDetector, FourthIdenticalStepStartsNewCycle)
{
    WatchdogEngine wd;
    wd.record_step("timeout", "d");
    wd.record_step("timeout", "d");
    EXPECT_EQ(wd.record_step("timeout", "d").status, WatchdogStatus::StuckInLoop);
    // cycle restarted: identical steps 1..2 are Ok again, step 3 fires again.
    EXPECT_EQ(wd.record_step("timeout", "d").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("timeout", "d").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("timeout", "d").status, WatchdogStatus::StuckInLoop);
}

// --- 2. counter resets on progress (error text change / diff change) ---------

TEST(WatchdogRepeatDetector, ErrorChangeResetsCounter)
{
    WatchdogEngine wd;
    EXPECT_EQ(wd.record_step("err-a", "diff-1").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("err-a", "diff-1").status, WatchdogStatus::Ok);
    // progress: different error text — counter must reset, never fire here.
    EXPECT_EQ(wd.record_step("err-b", "diff-1").status, WatchdogStatus::Ok);
    // back to err-a: only the first of the new run.
    EXPECT_EQ(wd.record_step("err-a", "diff-1").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("err-a", "diff-1").status, WatchdogStatus::Ok);
    // third in a row of the *new* run fires.
    EXPECT_EQ(wd.record_step("err-a", "diff-1").status, WatchdogStatus::StuckInLoop);
}

TEST(WatchdogRepeatDetector, DiffChangeResetsCounter)
{
    WatchdogEngine wd;
    EXPECT_EQ(wd.record_step("err", "diff-1").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("err", "diff-1").status, WatchdogStatus::Ok);
    // progress: diff changed (git state moved) — counter resets.
    EXPECT_EQ(wd.record_step("err", "diff-2").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("err", "diff-1").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("err", "diff-1").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("err", "diff-1").status, WatchdogStatus::StuckInLoop);
}

// --- 3. threshold + reset -----------------------------------------------------

TEST(WatchdogRepeatDetector, CustomThresholdFive)
{
    WatchdogEngine wd{5};
    for (int i = 0; i < 4; ++i) EXPECT_EQ(wd.record_step("e", "d").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("e", "d").status, WatchdogStatus::StuckInLoop);
}

TEST(WatchdogRepeatDetector, ResetClearsState)
{
    WatchdogEngine wd;
    EXPECT_EQ(wd.record_step("e", "d").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("e", "d").status, WatchdogStatus::Ok);
    wd.reset();
    // After reset the counter is gone: 2 identical steps cannot fire (needs 3).
    EXPECT_EQ(wd.record_step("e", "d").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("e", "d").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("e", "d").status, WatchdogStatus::StuckInLoop);
}

TEST(WatchdogRepeatDetector, EmptyDiffIsPartOfState)
{
    WatchdogEngine wd;
    EXPECT_EQ(wd.record_step("e", "").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("e", "").status, WatchdogStatus::Ok);
    EXPECT_EQ(wd.record_step("e", "").status, WatchdogStatus::StuckInLoop);
    // Same error but a *non-empty* diff is a different state -> fresh counter.
    EXPECT_EQ(wd.record_step("e", "x").status, WatchdogStatus::Ok);
}

// --- 4. git checkpoints: create + rollback in a throwaway repo ----------------

TEST(WatchdogCheckpoint, CreateReturnsHeadHash)
{
    const auto repo = make_temp_repo();
    write_file(repo, "f.txt", "v1");
    commit_all(repo, "first");
    const auto expected = head_hash(repo);
    ASSERT_FALSE(expected.empty());

    const auto cp = WatchdogEngine::create_checkpoint(repo.string());
    ASSERT_TRUE(cp) << cp.error();
    EXPECT_EQ(*cp, expected);
    EXPECT_EQ(cp->size(), 40u);   // full SHA-1 hex, no trailing newline

    // Non-existent repo -> unexpected, never an empty Ok.
    const auto bad = WatchdogEngine::create_checkpoint("/does/not/exist");
    EXPECT_FALSE(bad);
    EXPECT_FALSE(bad.error().empty());
}

TEST(WatchdogCheckpoint, RollbackRestoresTrackedFileAndCleansUntracked)
{
    const auto repo = make_temp_repo();
    write_file(repo, "tracked.txt", "committed-v1");
    commit_all(repo, "first");

    const auto cp = WatchdogEngine::create_checkpoint(repo.string());
    ASSERT_TRUE(cp) << cp.error();

    // Working-tree modification (tracked file) + a brand-new untracked file.
    write_file(repo, "tracked.txt", "uncommitted-v2");
    write_file(repo, "untracked.txt", "garbage");
    ASSERT_EQ(read_file(repo, "tracked.txt"), "uncommitted-v2");   // sanity

    const auto rb = WatchdogEngine::rollback_to_checkpoint(repo.string(), *cp);
    ASSERT_TRUE(rb) << rb.error();

    std::ifstream in(repo / "tracked.txt");
    std::string got;
    in >> got;
    EXPECT_EQ(got, "committed-v1");                    // reset --hard restored it
    EXPECT_FALSE(fs::exists(repo / "untracked.txt"));  // clean -fd removed it
}

TEST(WatchdogCheckpoint, RollbackRejectsBogusHashAndEmptyArgs)
{
    const auto repo = make_temp_repo();
    write_file(repo, "f.txt", "v1");
    commit_all(repo, "first");

    EXPECT_FALSE(WatchdogEngine::rollback_to_checkpoint(repo.string(), "deadbeefdeadbeefdeadbeefdeadbeefdeadbeef").has_value());
    EXPECT_FALSE(WatchdogEngine::rollback_to_checkpoint(repo.string(), "").has_value());
    EXPECT_FALSE(WatchdogEngine::rollback_to_checkpoint("", "abc123").has_value());
    EXPECT_FALSE(WatchdogEngine::create_checkpoint("").has_value());
}

TEST(WatchdogCheckpoint, FullCycleKeepsWorkingTreeUsable)
{
    const auto repo = make_temp_repo();
    write_file(repo, "loop.txt", "start");
    commit_all(repo, "start");
    const auto cp = WatchdogEngine::create_checkpoint(repo.string());
    ASSERT_TRUE(cp);

    write_file(repo, "loop.txt", "regressed");
    ASSERT_TRUE(WatchdogEngine::rollback_to_checkpoint(repo.string(), *cp));

    std::string got;
    std::ifstream{repo / "loop.txt"} >> got;
    EXPECT_EQ(got, "start");

    // A second commit after rollback works: the engine left the repo sane.
    write_file(repo, "loop.txt", "fixed");
    commit_all(repo, "fix");
    const auto cp2 = WatchdogEngine::create_checkpoint(repo.string());
    ASSERT_TRUE(cp2) << cp2.error();
    EXPECT_NE(*cp2, *cp);
}