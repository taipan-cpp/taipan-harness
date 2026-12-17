// SPDX-License-Identifier: MIT
// libs/harness_core — ToolExecutorRegistry + BuiltinToolsPlugin (Wave 4.2b).
//
// `ToolExecutorRegistry` is the neutral tool contract (namespace taipan::harness):
// a name -> executor map where an executor is
// `std::expected<std::string, std::string>(std::string_view arguments_json)`.
// In Wave 4.2c both built-in tools and MCP tools plug into this same registry;
// that is why it lives here in the microkernel layer and is registered in the
// Context as a borrowed service (`ctx.provide<ToolExecutorRegistry>(&registry)`).
//
// The four built-in tools take C++26 argument structs parsed/validated by
// `taipan::codec::parse_into` (Fail-Fast); the structs live at namespace scope
// (g++-16 member splices of local class members are unsupported inside function
// bodies — AGENTS.md §4). Reflection machinery only wakes up in the one TU that
// includes parse_into with -freflection (src/builtin_tools.cpp); this header
// carries no reflection cost.
//
// Safety invariants (INTENTS.md §2 §4, ARCHITECTURE.md ACL #2):
//   * file tools are sandboxed to `workspace_root` (canonical path check, no
//     `../` or absolute-path escape);
//   * run_command spawns `/bin/sh -c` in its own process group (`setpgid(0,0)`),
//     reads stdout/stderr non-blocking, hard-kills the group with
//     `kill(-pgid, SIGKILL)` on timeout, and truncates captured output to 32 KiB
//     in memory — never on disk.

#ifndef TAIPAN_HARNESS_BUILTIN_TOOLS_HPP
#define TAIPAN_HARNESS_BUILTIN_TOOLS_HPP

#include "taipan/harness/context.hpp"

#include "taipan/codec/annotations.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace taipan::harness {

// --- argument DTOs for taipan::codec::parse_into -------------------------------
// Reflected structs: non-static data members at namespace scope, P3394
// annotations on the members parsed by parse_into's own rung (AGENTS.md §4).

struct read_file_args {
    [[=taipan::openapi::min_length{1}]] std::string path;
    std::optional<int> start_line;  // 1-based, inclusive
    std::optional<int> end_line;    // 1-based, inclusive
};

struct write_file_args {
    [[=taipan::openapi::min_length{1}]] std::string path;
    std::string content;
};

struct edit_spec {
    [[=taipan::openapi::min_length{0}]] std::string old_string;
    std::string new_string;
};

struct multi_edit_args {
    [[=taipan::openapi::min_length{1}]] std::string path;
    std::vector<edit_spec> edits;
};

struct run_command_args {
    [[=taipan::openapi::min_length{1}]] std::string command;
    [[=taipan::openapi::min_val{1}, =taipan::openapi::max_val{3600000}]] std::optional<int> timeout_ms;
};

// --- Tool executor registry ----------------------------------------------------

/// Neutral tool contract (namespace taipan::harness): a name -> executor map.
/// An executor is `std::expected<std::string, std::string>(std::string_view
/// arguments_json)`. Wave 4.2c adds an optional `input_schema` (JSON text) so
/// the AgentLoop can pass the registered tools' schemas to the worker LLM —
/// the registry stays reflection-free; schema strings are owner by the caller.
class ToolExecutorRegistry {
  public:
    using executor_t = std::function<std::expected<std::string, std::string>(std::string_view)>;

    struct ToolInfo {
        std::string name;
        std::string input_schema;   // JSON text (may be empty)
    };

    void add_tool(std::string name, executor_t executor, std::string input_schema = {})
    {
        if (name.empty()) return;
        entries_[std::move(name)] = Entry{std::move(executor), std::move(input_schema)};
    }

    [[nodiscard]] auto call(std::string_view name, std::string_view arguments_json) const
        -> std::expected<std::string, std::string>
    {
        auto it = entries_.find(std::string{name});
        if (it == entries_.end()) return std::unexpected("unknown tool: " + std::string{name});
        return it->second.executor(arguments_json);
    }

    [[nodiscard]] auto names() const -> std::vector<std::string>
    {
        std::vector<std::string> out;
        out.reserve(entries_.size());
        for (const auto& [name, _] : entries_) out.push_back(name);
        return out;
    }

    [[nodiscard]] auto tools() const -> std::vector<ToolInfo>
    {
        std::vector<ToolInfo> out;
        out.reserve(entries_.size());
        for (const auto& [name, e] : entries_) out.push_back(ToolInfo{name, e.input_schema});
        return out;
    }

    [[nodiscard]] auto empty() const noexcept -> bool { return entries_.empty(); }

  private:
    struct Entry {
        executor_t executor;
        std::string input_schema;
    };
    std::unordered_map<std::string, Entry> entries_;
};

// --- Builtin tools plugin ------------------------------------------------------

/// Mounts the four safe built-in tools into the Context's ToolExecutorRegistry:
/// read_file, write_file, multi_edit, run_command. The registry itself is owned
/// by the plugin (it outlives the Context that receives the borrowed pointer).
class BuiltinToolsPlugin final : public IPlugin {
  public:
    explicit BuiltinToolsPlugin(std::string workspace_root);

    void on_mount(Context& ctx) override;
    void on_dispose() noexcept override {}  // nothing owned outside the registry

    [[nodiscard]] auto registry() noexcept -> ToolExecutorRegistry& { return registry_; }
    [[nodiscard]] auto workspace_root() const noexcept -> const std::string& { return workspace_root_; }

  private:
    std::string workspace_root_;
    ToolExecutorRegistry registry_;
};

} // namespace taipan::harness

#endif // TAIPAN_HARNESS_BUILTIN_TOOLS_HPP
