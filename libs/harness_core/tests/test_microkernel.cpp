// SPDX-License-Identifier: MIT
// libs/harness_core/tests/test_microkernel.cpp — Wave 4.2b microkernel tests.
//
// Covers (per the 4.2b plan):
//   * Context::fork() / dispose() RAII: a subscription and a plugin in the
//     child work until dispose(); after dispose() no more events reach the
//     child's handler and on_dispose() was called (LeakSanitizer-clean: all
//     counters live on the test stack, never inside the destroyed plugin).
//   * BuiltinToolsPlugin: write_file, read_file by line range, multi_edit
//     (success + error on ambiguous match), ../ path-traversal guard.
//   * run_command: fast command, kill of a hung `sleep 30` (~100-200 ms with
//     timed_out=true), >32 KiB output truncated in memory.
//
// The reflection rung (parse_into of the tool argument structs) wakes up in
// THIS TU via the taipan::codec INTERFACE -freflection propagation.

#include "taipan/harness/context.hpp"
#include "taipan/harness/builtin_tools.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

using namespace taipan::harness;

namespace {

std::atomic<int> g_suite_counter{0};

struct TestEvent {
    int value = 0;
};

/// Plugin whose dispose hook writes to a test-stack counter. The plugin body
/// itself is destroyed with the child Context (parent dispose / reset), so its
/// own fields must never be read afterwards; the stack counter stays alive.
struct StackPlugin final : public IPlugin {
    std::function<void()> on_dispose_fn;
    void on_mount(Context&) override {}
    void on_dispose() noexcept override { if (on_dispose_fn) on_dispose_fn(); }
};

// --- fixtures ------------------------------------------------------------------

class MicrokernelTest : public ::testing::Test {
  protected:
    void SetUp() override
    {
        const int n = ++g_suite_counter;
        tmpdir_ = std::filesystem::temp_directory_path() / ("taipan_mk_" + std::to_string(::getpid()) + "_" + std::to_string(n));
        std::filesystem::create_directories(tmpdir_);
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(tmpdir_, ec);
    }

    [[nodiscard]] auto tmpdir() const -> const std::filesystem::path& { return tmpdir_; }

    /// Mount a fresh BuiltinToolsPlugin into a fresh Context; the returned raw
    /// pointer stays valid for the Context's lifetime (the plugin is owned by
    /// the Context).
    [[nodiscard]] auto mount_tools() -> std::pair<std::unique_ptr<Context>, BuiltinToolsPlugin*>
    {
        auto plugin = std::make_unique<BuiltinToolsPlugin>(tmpdir_.string());
        BuiltinToolsPlugin* raw = plugin.get();
        auto ctx = std::make_unique<Context>();
        ctx->install(std::move(plugin));
        return {std::move(ctx), raw};
    }

  private:
    std::filesystem::path tmpdir_;
};

// --- fork / dispose RAII -------------------------------------------------------

TEST_F(MicrokernelTest, fork_child_subscription_and_plugin_live_until_dispose)
{
    int event_count = 0;
    int dispose_hits = 0;

    auto parent = std::make_unique<Context>();
    Context* child = parent->fork();

    child->subscribe<TestEvent>([&event_count](const TestEvent& e) { event_count += e.value; });

    auto plugin = std::make_unique<StackPlugin>();
    plugin->on_dispose_fn = [&dispose_hits]() noexcept { ++dispose_hits; };
    child->install(std::move(plugin));

    child->bus().emit(TestEvent{5});
    EXPECT_EQ(event_count, 5);
    EXPECT_EQ(dispose_hits, 0);

    child->dispose();
    EXPECT_TRUE(child->is_disposed());
    EXPECT_EQ(dispose_hits, 1);

    child->bus().emit(TestEvent{7});
    EXPECT_EQ(event_count, 5);  // subscription unsubscribed by dispose()

    parent->dispose();  // idempotent for the already-disposed child
    EXPECT_EQ(dispose_hits, 1);
}

TEST_F(MicrokernelTest, fork_child_destroyed_with_parent_cleans_raii_state)
{
    int event_count = 0;
    int dispose_hits = 0;

    auto parent = std::make_unique<Context>();
    Context* child = parent->fork();
    child->subscribe<TestEvent>([&event_count](const TestEvent& e) { event_count += e.value; });

    auto plugin = std::make_unique<StackPlugin>();
    plugin->on_dispose_fn = [&dispose_hits]() noexcept { ++dispose_hits; };
    child->install(std::move(plugin));

    child->bus().emit(TestEvent{3});
    EXPECT_EQ(event_count, 3);
    EXPECT_EQ(dispose_hits, 0);

    parent.reset();  // ~Context(parent) → child dispose → unsub + on_dispose + destroy
    EXPECT_EQ(event_count, 3);
    EXPECT_EQ(dispose_hits, 1);
}

TEST_F(MicrokernelTest, service_registry_provide_and_inject)
{
    auto ctx = std::make_unique<Context>();
    ToolExecutorRegistry reg;
    ctx->registry().provide<ToolExecutorRegistry>(&reg);
    EXPECT_EQ(ctx->registry().inject<ToolExecutorRegistry>(), &reg);
    ctx->dispose();
    EXPECT_EQ(ctx->registry().inject<ToolExecutorRegistry>(), &reg);  // service lives on (borrowed)
}

// --- BuiltinToolsPlugin: write_file / read_file --------------------------------

TEST_F(MicrokernelTest, write_file_and_read_file_by_line_range)
{
    auto [ctx, raw] = mount_tools();
    ToolExecutorRegistry& reg = raw->registry();

    auto written = reg.call("write_file",
                            R"({"path":"notes.txt","content":"line one\nline two\nline three\nline four\nline five"})");
    ASSERT_TRUE(written) << written.error();

    auto all = reg.call("read_file", R"({"path":"notes.txt"})");
    ASSERT_TRUE(all);
    EXPECT_EQ(*all, "line one\nline two\nline three\nline four\nline five");

    auto slice = reg.call("read_file", R"({"path":"notes.txt","start_line":2,"end_line":4})");
    ASSERT_TRUE(slice);
    EXPECT_EQ(*slice, "line two\nline three\nline four");

    auto one = reg.call("read_file", R"({"path":"notes.txt","start_line":3,"end_line":3})");
    ASSERT_TRUE(one);
    EXPECT_EQ(*one, "line three");
}

TEST_F(MicrokernelTest, multi_edit_success_and_ambiguous_match_error)
{
    auto [ctx, raw] = mount_tools();
    ToolExecutorRegistry& reg = raw->registry();

    auto written = reg.call("write_file", R"({"path":"edit.txt","content":"line one\nline two\nline three\n"})");
    ASSERT_TRUE(written) << written.error();

    auto ok = reg.call("multi_edit",
                       R"({"path":"edit.txt","edits":"[{\"old_string\":\"line two\",\"new_string\":\"line dos\"}]"})");
    ASSERT_TRUE(ok);
    EXPECT_NE(ok->find("applied 1 edits"), std::string::npos);

    auto check = reg.call("read_file", R"({"path":"edit.txt"})");
    ASSERT_TRUE(check);
    EXPECT_EQ(*check, "line one\nline dos\nline three");

    auto ambiguous = reg.call("multi_edit",
                              R"({"path":"edit.txt","edits":"[{\"old_string\":\"line \",\"new_string\":\"LINE \"}]"})");
    ASSERT_FALSE(ambiguous);
    EXPECT_NE(ambiguous.error().find("ambiguous match"), std::string::npos);

    auto clean = reg.call("multi_edit",
                          R"({"path":"edit.txt","edits":"[{\"old_string\":\"line three\",\"new_string\":\"line tres\"}]"})");
    ASSERT_TRUE(clean);
    auto final_text = reg.call("read_file", R"({"path":"edit.txt"})");
    ASSERT_TRUE(final_text);
    EXPECT_EQ(*final_text, "line one\nline dos\nline tres");
}

TEST_F(MicrokernelTest, file_tools_guard_against_path_traversal)
{
    auto [ctx, raw] = mount_tools();
    ToolExecutorRegistry& reg = raw->registry();

    auto up = reg.call("write_file", R"({"path":"../escape.txt","content":"x"})");
    ASSERT_FALSE(up);
    EXPECT_NE(up.error().find("escapes workspace root"), std::string::npos);

    auto read_abs = reg.call("read_file", R"({"path":"sub/../../etc/hostname"})");
    ASSERT_FALSE(read_abs);
    EXPECT_NE(read_abs.error().find("escapes workspace root"), std::string::npos);

    // inside the root: allowed
    auto ok = reg.call("write_file", R"({"path":"subdir/ok.txt","content":"inside"})");
    ASSERT_TRUE(ok) << ok.error();
    auto back = reg.call("read_file", R"({"path":"subdir/ok.txt"})");
    ASSERT_TRUE(back);
    EXPECT_EQ(*back, "inside");
}

// --- run_command ---------------------------------------------------------------

TEST_F(MicrokernelTest, run_command_fast_and_timeout_kill)
{
    auto [ctx, raw] = mount_tools();
    ToolExecutorRegistry& reg = raw->registry();

    auto fast = reg.call("run_command", R"({"command":"echo hi"})");
    ASSERT_TRUE(fast);
    EXPECT_NE(fast->find("exit_code=0"), std::string::npos);
    EXPECT_NE(fast->find("timed_out=false"), std::string::npos);
    EXPECT_NE(fast->find("stdout=hi"), std::string::npos);

    const auto start = std::chrono::steady_clock::now();
    auto hung = reg.call("run_command", R"({"command":"sleep 30","timeout_ms":100})");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    // kill(-pgid, SIGKILL) ⇒ non-zero exit code ⇒ tool error (std::unexpected)
    ASSERT_FALSE(hung) << "expected tool error after SIGKILL, got: " << hung.value_or("");
    EXPECT_NE(hung.error().find("timed_out=true"), std::string::npos);
    EXPECT_NE(hung.error().find("exit_code=137"), std::string::npos);
    EXPECT_LT(elapsed.count(), 2000) << "kill(-pgid, SIGKILL) must not wait for sleep 30";
}

TEST_F(MicrokernelTest, run_command_truncates_output_above_32KiB_in_memory)
{
    auto [ctx, raw] = mount_tools();
    ToolExecutorRegistry& reg = raw->registry();

    // 40 KiB of spaces via shell builtin printf — nothing hits the disk.
    auto big = reg.call("run_command", R"({"command":"printf '%*s' 40000","timeout_ms":5000})");
    ASSERT_TRUE(big) << big.error();
    EXPECT_NE(big->find("[truncated]"), std::string::npos);
    EXPECT_NE(big->find("timed_out=false"), std::string::npos);

    const std::size_t stdout_pos = big->find("stdout=");
    ASSERT_NE(stdout_pos, std::string::npos);
    const std::size_t payload_start = stdout_pos + 7;
    const std::size_t stderr_pos = big->find("\nstderr=", payload_start);
    const std::size_t payload_len = (stderr_pos == std::string::npos) ? big->size() - payload_start : stderr_pos - payload_start;
    EXPECT_LE(payload_len, 32768) << "captured output must be truncated to 32 KiB in memory";
}

TEST_F(MicrokernelTest, write_file_decodes_json_unicode_escapes_to_disk)
{
    auto [ctx, raw] = mount_tools();
    ToolExecutorRegistry& reg = raw->registry();

    // Cloud models emit `\u003c`/`\u003e`/`\u0026` and Cyrillic as `\uXXXX`.
    auto written = reg.call("write_file",
                            R"({"path":"unicode.cpp","content":"#include \u003ciostream\u003e\nint main() { std::cout \u003c\u003c \"Hi\"; }"})");
    ASSERT_TRUE(written) << written.error();

    auto back = reg.call("read_file", R"({"path":"unicode.cpp"})");
    ASSERT_TRUE(back) << back.error();
    EXPECT_EQ(*back, "#include <iostream>\nint main() { std::cout << \"Hi\"; }");

    auto cyr = reg.call("write_file",
                        R"({"path":"cyr.txt","content":"\u041f\u0440\u0438\u0432\u0435\u0442"})");
    ASSERT_TRUE(cyr) << cyr.error();
    auto cyr_back = reg.call("read_file", R"({"path":"cyr.txt"})");
    ASSERT_TRUE(cyr_back) << cyr_back.error();
    EXPECT_EQ(*cyr_back, "Привет");
}

TEST_F(MicrokernelTest, multi_edit_decodes_json_unicode_escapes_in_edits)
{
    auto [ctx, raw] = mount_tools();
    ToolExecutorRegistry& reg = raw->registry();

    auto written = reg.call("write_file", R"({"path":"m.txt","content":"line one\nline two\nline three\n"})");
    ASSERT_TRUE(written) << written.error();

    auto ok = reg.call("multi_edit",
                       R"({"path":"m.txt","edits":"[{\"old_string\":\"line two\",\"new_string\":\"\u043f\u0440\u0438\u0432\u0435\u0442\"}]"})");
    ASSERT_TRUE(ok) << ok.error();

    auto back = reg.call("read_file", R"({"path":"m.txt"})");
    ASSERT_TRUE(back) << back.error();
    EXPECT_EQ(*back, "line one\nпривет\nline three");
}

TEST_F(MicrokernelTest, run_command_nonzero_exit_code_is_error)
{
    auto [ctx, raw] = mount_tools();
    ToolExecutorRegistry& reg = raw->registry();

    auto res = reg.call("run_command", R"({"command":"bash -c 'exit 1'","timeout_ms":5000})");
    ASSERT_FALSE(res) << "non-zero exit must surface as std::unexpected, got: " << *res;
    EXPECT_NE(res.error().find("exit_code=1"), std::string::npos);
    EXPECT_NE(res.error().find("timed_out=false"), std::string::npos);

    // zero exit stays success
    auto ok = reg.call("run_command", R"({"command":"bash -c 'exit 0'","timeout_ms":5000})");
    ASSERT_TRUE(ok) << ok.error();
    EXPECT_NE(ok->find("exit_code=0"), std::string::npos);
}

} // namespace
