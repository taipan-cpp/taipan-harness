// SPDX-License-Identifier: MIT
// libs/harness_core — ToolExecutorRegistry + BuiltinToolsPlugin internals (Wave 4.2b).
//
// This is the ONLY translation unit of harness_core that pays the -freflection
// cost: the four argument structs are parsed/validated here through
// `taipan::codec::parse_into<Args>` (the same rung taipan::mcp uses). The
// microkernel header (context.hpp) carries zero reflected types and compiles
// instantly (INTENTS.md §2, AGENTS.md §4/§7).
//
// Safety invariants enforced below:
//   * file tools: weakly_canonical(path) must BE the workspace root or live
//     strictly inside it — catches `../`, absolute escapes and symlink tricks;
//   * run_command spawns `/bin/sh -c` in its own process group (setpgid(0,0)),
//     reads stdout/stderr non-blocking, hard-kills the group with
//     `kill(-pgid, SIGKILL)` on timeout, and truncates captured output to 32
//     KiB per channel in memory — never on disk.

#include "taipan/harness/builtin_tools.hpp"

#include "taipan/codec/event_stream.hpp"
#include "taipan/codec/json_lexer.hpp"
#include "taipan/codec/parse_into.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace taipan::harness {

using taipan::codec::event_stream;
using taipan::codec::json_lex;
using taipan::codec::parse_into;

namespace {

constexpr std::size_t kMaxCapture = 32UL << 10;  // 32 KiB per channel, in memory
constexpr std::size_t kMaxFileBytes = 1UL << 20;  // 1 MiB — never a giant log

// --- JSON unicode-escape decoding ---------------------------------------------
// Cloud models (GigaChat included) serialize `<`, `>`, `&` and Cyrillic as
// `\uXXXX` inside `tool_calls` arguments. taipan::codec::json_lex keeps `\u`
// escapes verbatim, so builtin tools write literal `u003c` to disk. This pass
// runs over the *raw* arguments JSON text before lexing and decodes every real
// `\uXXXX` escape (surrogate pairs `\uD800..\uDBFF` + `\uDC00..\uDFFF` become
// one UTF-8 code point; lone surrogates become U+FFFD). Plain escapes
// (`\\`, `\"`, `\n`, ...) are left untouched for json_lex below. A `\\` before
// `u` is an escaped backslash and is preserved verbatim (`\\u003c` stays the
// four characters `\u003c`).
[[nodiscard]] inline auto json_hex_digit(char c) noexcept -> int
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline void json_append_utf8(char32_t cp, std::string& out)
{
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp <= 0x7F) {
        out += static_cast<char>(cp);
    } else if (cp <= 0x7FF) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

[[nodiscard]] inline auto json_decode_unicode_escapes(std::string_view raw) -> std::string
{
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size();) {
        const char c = raw[i];
        if (c != '\\' || i + 1 >= raw.size()) {
            out += c;
            ++i;
            continue;
        }
        const char n = raw[i + 1];
        if (n != 'u') {           // escaped backslash / quote / slash / ... keep for json_lex
            out += '\\';
            out += n;
            i += 2;
            continue;
        }
        if (i + 6 > raw.size()) {  // not enough source for u + 4 hex digits
            out += '\\';
            out += 'u';
            i += 2;
            continue;
        }
        char32_t cp = 0;
        bool ok = true;
        for (int h = 0; h < 4; ++h) {
            const int d = json_hex_digit(raw[i + 2 + h]);
            if (d < 0) { ok = false; break; }
            cp = (cp << 4) | static_cast<char32_t>(d);
        }
        if (!ok) {
            out += '\\';
            out += 'u';
            i += 2;
            continue;
        }
        std::size_t j = i + 6;
        if (cp >= 0xD800 && cp <= 0xDBFF && j + 6 <= raw.size() && raw[j] == '\\' && raw[j + 1] == 'u') {
            char32_t lo = 0;
            bool lok = true;
            for (int h = 0; h < 4; ++h) {
                const int d = json_hex_digit(raw[j + 2 + h]);
                if (d < 0) { lok = false; break; }
                lo = (lo << 4) | static_cast<char32_t>(d);
            }
            if (lok && lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                j += 6;
            }
        }
        json_append_utf8(cp, out);
        i = j;
    }
    return out;
}

// Single-chunk source for json_lex (the lexer coroutine is resumed through its
// Generator iterator exactly once — no template proxy around the coroutine
// call, AGENTS.md §4).
[[nodiscard]] inline auto json_line_source(std::string text) -> taipan::codec::Generator<std::span<const char>>
{
    if (!text.empty()) co_yield std::span<const char>{text.data(), text.size()};
}

template <typename Args>
[[nodiscard]] inline auto parse_args(std::string_view arguments_json) -> std::expected<Args, std::string>
{
    // Decode JSON `\uXXXX` escapes (incl. UTF-16 surrogate pairs) that cloud
    // models emit for `<`, `>`, `&`, Cyrillic — before the lexer sees the text.
    std::string text = json_decode_unicode_escapes(arguments_json.empty() ? "{}" : arguments_json);
    auto chunks = json_line_source(std::move(text));
    auto lexed = json_lex(chunks);
    event_stream es{lexed};
    auto parsed = parse_into<Args>(es);
    if (!parsed) {
        const auto& e = parsed.error();
        return std::unexpected("invalid params: " + std::string{taipan::codec::parse_error_kind_name(e.kind)} +
                               " (field=" + e.field + ") " + e.detail);
    }
    return *std::move(parsed);
}

/// Canonical workspace check: `target` must BE the root or live strictly
/// inside it. Both sides are weakly_canonical'd (no trailing-slash games, no
/// `..` collapse, no symlink escape).
[[nodiscard]] inline auto inside_workspace(const std::filesystem::path& target,
                                           const std::filesystem::path& root) -> bool
{
    const auto canon = [](const std::filesystem::path& p) {
        return std::filesystem::weakly_canonical(p).lexically_normal();
    };
    const auto t = canon(target);
    const auto r = canon(root);
    if (t == r) return true;
    const std::string ts = t.string();
    const std::string rs = r.string();
    return ts.size() > rs.size() + 1 && ts.compare(0, rs.size(), rs) == 0 && ts[rs.size()] == '/';
}

[[nodiscard]] inline auto read_file_text(const std::filesystem::path& p, std::string& out) -> std::expected<void, std::string>
{
    std::ifstream in{p, std::ios::binary};
    if (!in) return std::unexpected("read_file: cannot open " + p.string());
    out.assign(std::istreambuf_iterator<char>{in}, {});
    if (out.size() > kMaxFileBytes) {
        out.resize(kMaxFileBytes);
        out += "\n[truncated to 1 MiB]";
    }
    return {};
}

[[nodiscard]] inline auto lines_slice(const std::string& text, std::optional<int> start, std::optional<int> end)
    -> std::expected<std::string, std::string>
{
    std::vector<std::string_view> lines;
    lines.reserve(256);
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::size_t line_end = (nl == std::string_view::npos) ? text.size() : nl;
        lines.emplace_back(text.data() + pos, line_end - pos);
        pos = (nl == std::string_view::npos) ? text.size() : nl + 1;
    }
    const int n = static_cast<int>(lines.size());
    if (n == 0) return std::string{};
    int s = start.value_or(1);
    int e = end.value_or(n);
    if (s < 1) s = 1;
    if (e < 1) e = 1;
    if (s > n) s = n;
    if (e > n) e = n;
    --s;  // 1-based -> 0-based inclusive
    --e;
    if (e < s) return std::unexpected("read_file: end_line before start_line");
    std::string out;
    out.reserve((e - s + 2) * 64);
    for (int i = s; i <= e; ++i) {
        if (i != s) out += '\n';
        out += lines[static_cast<std::size_t>(i)];
    }
    return out;
}

// --- run_command plumbing ------------------------------------------------------

struct pipe_fds {
    int rd{-1};
    int wr{-1};
};

[[nodiscard]] inline auto make_pipe() -> std::expected<pipe_fds, std::string>
{
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) return std::unexpected("run_command: pipe failed: " + std::string{std::strerror(errno)});
    return pipe_fds{fds[0], fds[1]};
}

inline void close_fd(int& fd) noexcept
{
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

inline void set_nonblock(int fd) noexcept
{
    if (fd >= 0) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

/// Drain one non-blocking fd into buf (capped at kMaxCapture). Returns 0 on
/// EOF, 1 if more data may arrive, -1 on error.
inline auto capture_fd(int fd, std::string& buf, bool& truncated) -> int
{
    char scratch[8192];
    for (;;) {
        const auto n = ::read(fd, scratch, sizeof(scratch));
        if (n > 0) {
            if (buf.size() < kMaxCapture) {
                const std::size_t room = kMaxCapture - buf.size();
                buf.append(scratch, std::min<std::size_t>(static_cast<std::size_t>(n), room));
            } else {
                truncated = true;
            }
        } else if (n == 0) {
            return 0;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 1;
            return -1;
        }
    }
}

struct run_command_result {
    int exit_code{-1};
    bool timed_out{false};
    bool truncated{false};
    std::string stdout_text;
    std::string stderr_text;
};

[[nodiscard]] inline auto run_command_impl(const std::string& command, int timeout_ms)
    -> std::expected<run_command_result, std::string>
{
    run_command_result result;
    auto out_p = make_pipe();
    if (!out_p) return std::unexpected(out_p.error());
    auto err_p = make_pipe();
    if (!err_p) return std::unexpected(err_p.error());

    const pid_t pid = ::fork();
    if (pid < 0) {
        close_fd(out_p->rd);
        close_fd(out_p->wr);
        close_fd(err_p->rd);
        close_fd(err_p->wr);
        return std::unexpected("run_command: fork failed: " + std::string{std::strerror(errno)});
    }
    if (pid == 0) {  // child: own process group, dup pipes, exec /bin/sh -c
        ::setpgid(0, 0);
        if (::dup2(out_p->wr, STDOUT_FILENO) < 0 || ::dup2(err_p->wr, STDERR_FILENO) < 0) ::_exit(127);
        close_fd(out_p->rd);
        close_fd(out_p->wr);
        close_fd(err_p->rd);
        close_fd(err_p->wr);
        ::execl("/bin/sh", "sh", "-c", command.c_str(), nullptr);
        ::_exit(127);
    }

    close_fd(out_p->wr);
    close_fd(err_p->wr);
    set_nonblock(out_p->rd);
    set_nonblock(err_p->rd);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{timeout_ms};
    bool out_done = false, err_done = false;
    bool out_trunc = false, err_trunc = false;

    while (!out_done || !err_done) {
        const auto now = std::chrono::steady_clock::now();
        const long remaining = now >= deadline
                                   ? 0
                                   : std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        struct pollfd fds[2] = {{out_p->rd, POLLIN, 0}, {err_p->rd, POLLIN, 0}};
        const int ready = ::poll(fds, 2, remaining > 0 ? std::min<long>(remaining, 50) : 0);

        if (ready > 0) {
            if (!out_done && (fds[0].revents & (POLLIN | POLLHUP))) {
                out_done = (capture_fd(out_p->rd, result.stdout_text, out_trunc) == 0);
            }
            if (!err_done && (fds[1].revents & (POLLIN | POLLHUP))) {
                err_done = (capture_fd(err_p->rd, result.stderr_text, err_trunc) == 0);
            }
        } else if (remaining <= 0) {
            result.timed_out = true;
            break;
        }
        // ready < 0 (EINTR): loop again with the remaining budget.
    }

    if (result.timed_out) {
        // hard kill of the whole process group (INTENTS.md §2 / ARCHITECTURE ACL #2)
        ::kill(-pid, SIGKILL);
    }
    if (!out_done) capture_fd(out_p->rd, result.stdout_text, out_trunc);
    if (!err_done) capture_fd(err_p->rd, result.stderr_text, err_trunc);
    close_fd(out_p->rd);
    close_fd(err_p->rd);

    int status = 0;
    for (;;) {
        const int w = ::waitpid(pid, &status, 0);
        if (w >= 0) break;
        if (errno != EINTR) return std::unexpected("run_command: waitpid failed: " + std::string{std::strerror(errno)});
    }
    if (WIFEXITED(status)) result.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) result.exit_code = 128 + WTERMSIG(status);

    result.truncated = out_trunc || err_trunc;
    return result;
}

// --- the four tools ------------------------------------------------------------

[[nodiscard]] auto tool_read_file(const BuiltinToolsPlugin* self, std::string_view args_json)
    -> std::expected<std::string, std::string>
{
    auto args = parse_args<read_file_args>(args_json);
    if (!args) return std::unexpected(args.error());
    const auto target = std::filesystem::path{self->workspace_root()} / std::string{args->path};
    if (!inside_workspace(target, self->workspace_root()))
        return std::unexpected("read_file: path escapes workspace root: " + args->path);
    std::string text;
    if (auto r = read_file_text(target, text); !r) return std::unexpected(r.error());
    auto out = lines_slice(text, args->start_line, args->end_line);
    if (!out) return std::unexpected(out.error());
    return *std::move(out);
}

[[nodiscard]] auto tool_write_file(const BuiltinToolsPlugin* self, std::string_view args_json)
    -> std::expected<std::string, std::string>
{
    auto args = parse_args<write_file_args>(args_json);
    if (!args) return std::unexpected(args.error());
    const auto target = std::filesystem::path{self->workspace_root()} / std::string{args->path};
    if (!inside_workspace(target, self->workspace_root()))
        return std::unexpected("write_file: path escapes workspace root: " + args->path);
    const auto parent = target.parent_path();
    if (!parent.empty() && !std::filesystem::exists(parent)) {
        std::error_code ec;
        if (!std::filesystem::create_directories(parent, ec) && !std::filesystem::exists(parent))
            return std::unexpected("write_file: cannot create directory " + parent.string() + ": " + ec.message());
    }
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if (!out) return std::unexpected("write_file: cannot open " + args->path);
    out.write(args->content.data(), static_cast<std::streamsize>(args->content.size()));
    if (!out) return std::unexpected("write_file: write failed for " + args->path);
    return "ok: wrote " + std::to_string(args->content.size()) + " bytes to " + args->path;
}

[[nodiscard]] auto tool_multi_edit(const BuiltinToolsPlugin* self, std::string_view args_json)
    -> std::expected<std::string, std::string>
{
    auto args = parse_args<multi_edit_args>(args_json);
    if (!args) return std::unexpected(args.error());
    const auto target = std::filesystem::path{self->workspace_root()} / std::string{args->path};
    if (!inside_workspace(target, self->workspace_root()))
        return std::unexpected("multi_edit: path escapes workspace root: " + args->path);
    auto edits = parse_args<std::vector<edit_spec>>(args->edits);
    if (!edits) return std::unexpected("multi_edit: invalid edits JSON: " + edits.error());
    if (edits->empty()) return std::unexpected("multi_edit: edits array is empty");
    std::string text;
    {
        std::ifstream in(target, std::ios::binary);
        if (!in) return std::unexpected("multi_edit: cannot open " + args->path);
        text.assign(std::istreambuf_iterator<char>{in}, {});
    }
    std::size_t applied = 0;
    for (const auto& edit : *edits) {
        if (edit.old_string.empty()) return std::unexpected("multi_edit: empty old_string");
        std::size_t count = 0, pos = 0;
        while ((pos = text.find(edit.old_string, pos)) != std::string::npos) {
            ++count;
            pos += edit.old_string.size();  // non-overlapping occurrences
        }
        if (count != 1)
            return std::unexpected("multi_edit: ambiguous match for edit #" + std::to_string(applied + 1) +
                                   " (" + std::to_string(count) + " occurrences)");
        pos = text.find(edit.old_string);
        text.replace(pos, edit.old_string.size(), edit.new_string);
        ++applied;
    }
    {
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) return std::unexpected("multi_edit: cannot write " + args->path);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    return "ok: applied " + std::to_string(applied) + " edits to " + args->path;
}

[[nodiscard]] auto tool_run_command([[maybe_unused]] const BuiltinToolsPlugin* self, std::string_view args_json)
    -> std::expected<std::string, std::string>
{
    auto args = parse_args<run_command_args>(args_json);
    if (!args) return std::unexpected(args.error());
    const int timeout_ms = args->timeout_ms.value_or(60000);
    if (timeout_ms < 1) return std::unexpected("run_command: timeout_ms must be >= 1");
    auto run = run_command_impl(args->command, timeout_ms);
    if (!run) return std::unexpected(run.error());
    std::string result = "exit_code=" + std::to_string(run->exit_code) + "\ntimed_out=" +
                         (run->timed_out ? "true" : "false") + "\n";
    if (run->truncated) result += "[truncated]\n";
    result += "stdout=" + run->stdout_text + "\nstderr=" + run->stderr_text;
    // Surface a non-zero exit code as a tool error so AgentLoop / WatchdogEngine
    // see the failure (e.g. g++ compile errors) immediately instead of "ok".
    if (run->exit_code != 0) return std::unexpected(result);
    return result;
}

} // namespace

// --- BuiltinToolsPlugin --------------------------------------------------------

BuiltinToolsPlugin::BuiltinToolsPlugin(std::string workspace_root)
    : workspace_root_{std::move(workspace_root)}
{
    if (workspace_root_.empty()) workspace_root_ = std::filesystem::current_path().string();
}

void BuiltinToolsPlugin::on_mount(Context& ctx)
{
    registry_.add_tool("read_file", [this](std::string_view args_json) { return tool_read_file(this, args_json); },
                       R"({"type":"object","properties":{"path":{"type":"string"},"start_line":{"type":"integer"},"end_line":{"type":"integer"}},"required":["path"]})");
    registry_.add_tool("write_file", [this](std::string_view args_json) { return tool_write_file(this, args_json); },
                       R"({"type":"object","properties":{"path":{"type":"string"},"content":{"type":"string"}},"required":["path","content"]})");
    registry_.add_tool("multi_edit", [this](std::string_view args_json) { return tool_multi_edit(this, args_json); },
                       R"({"type":"object","properties":{"path":{"type":"string"},"edits":{"type":"string"}},"required":["path","edits"]})");
    registry_.add_tool("run_command", [this](std::string_view args_json) { return tool_run_command(this, args_json); },
                       R"({"type":"object","properties":{"command":{"type":"string"},"timeout_ms":{"type":"integer"}},"required":["command"]})");
    ctx.registry().provide<ToolExecutorRegistry>(&registry_);
}

} // namespace taipan::harness
