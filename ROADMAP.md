# Roadmap: `taipan-mcp`, `taipan-llm`, `taipan-watchdog` and `taipan-harness` (Stage 4)

## Current status: v0.1

- 87/87 tests pass under ASan + UBSan (`-std=c++26 -freflection -fsanitize=address,undefined`).
- Integration with `taipan-cpp/taipan` via CMake `FetchContent` (`taipan::codec`, `taipan::core`, `taipan::http1`, `taipan::http2`, `taipan::io::epoll`); no copied upstream sources in this repo.
- CLI alias `tpn` for the `taipan-harness` entrypoint.
- Safe child-process launch through `posix_spawnp` (no shell interpolation), under `setpgid` + `kill(-pgid)`.
- Per-wave AgentLoop budget defaults to `--max-turns 32`.

- [x] **Wave 1 (`libs/taipan_mcp`):** MCP core (JSON-RPC 2.0), reflective `inputSchema` generation from C++26 P2996 + P3394, and `StdioTransport` (10/10 tests).
- [x] **Wave 2 (`libs/taipan_mcp`):** Modern `StreamableHttpTransport` and the live `examples/mcp_demo_server` (14/14 tests).
- [x] **Wave 3 (`libs/taipan_mcp`):** MCP `Resources`, `Prompts`, string escaping of `CallToolResult`, and the reference `examples/realworld_mcp_server` (15/15 tests).
- [x] **Wave 4.1 (`libs/taipan_llm`):** Multi-provider streaming LLM client (`worker` + `architect` profiles, `base_url`, `HTTP_PROXY`/`CONNECT` proxy) and the streaming SSE `tool_calls` parser with Fail-Fast JSON validation (24/24 tests).
- [x] **Wave 4.2 (SDK isolation + Cordis-like microkernel + "Digital sheepdog"):**
  - Extraction of the LLM client into `libs/taipan_llm` (`taipan::llm`) and implementation of the autonomous `libs/taipan_watchdog` (`taipan::watchdog`).
  - Implementation of a light Cordis-like microkernel in `libs/harness_core` (`Context`, `EventBus`, `ServiceRegistry`, `IPlugin`), `BuiltinToolsPlugin`, `WatchdogPlugin`, `AgentLoop` (with the two-loop `Worker -> Architect` escalation) and `WaveQueue` (checkpoint before the wave, `git commit` on success, rollback on failure).
- [x] **Wave 4.3 (`taipan-harness` CLI/TUI + Self-extensible MCP Client Plugin):** Dynamic connection of MCP servers (`stdio` and `Streamable HTTP`), the `register_mcp_plugin` tool for on-the-fly generation, compilation, and hot-plugging of new C++26 MCP plugins by the agent, plus client throttling `min_request_interval_ms` (protection against 25 RPM / HTTP 429) and a compact terminal TUI. Child commands (git, MCP servers) are spawned safely with `posix_spawnp` (no shell interpolation) under `setpgid` + `kill(-pgid)`; the per-wave AgentLoop budget defaults to `--max-turns 32`.
- [ ] **Wave 4.4 (Native voice interface):** `VoicePlugin` with Push-to-Talk input via native C++ `whisper.cpp` and an optional `--tts` voice report.
- [ ] **Wave 4.5 (Mobile & Remote Headless Mode):** `--daemon` mode + `attach` over a local Unix socket, adaptive compact `--compact` output for smartphones, and the `deploy/remote-dev/` template (`Tailscale` + `tmux` + `mosh` + VM auto-sleep).

## Wave 5 (planned)

- [ ] **Extensible role pool `profiles` + `delegate_to`:** `taipan.json` grows a
  `profiles` array (any number of roles beyond `worker`/`architect`); an
  AgentLoop step may `delegate_to` a named profile, routing the next completion
  to that role without reconfiguring the harness.
- [ ] **Parallel `git worktree` waves:** concurrent waves each run in their own
  `git worktree add` checkout under a shared repo; `WaveQueue` schedules
  non-overlapping tool steps per worktree and merges checkpoints back to the
  main branch on success.
- [ ] **Inter-process quota limiter `/dev/shm`:** a small shared-memory segment
  (`/dev/shm/taipan-quota-*.sem`) with an atomic request counter so the
  `min_request_interval_ms` throttle is honoured across all harness processes
  on one host, not just within one process.
- [ ] **Batch night-shift scheduler:** a time-window planner ("night shift")
  that batches low-priority waves (bulk migrations, doc passes) into an
  off-hours schedule with a per-night step budget and a stop gate at sunrise.
- [ ] **Cross-platform adapters `kqueue`/`IOCP` + Win32 Job Objects:** the
  `taipan::io::epoll` budget gains sibling adapters (`kqueue` for macOS/BSD,
  `IOCP` for Windows); on Windows the child-process safety net moves from
  `setpgid`/`kill(-pgid)` to Win32 Job Objects with `TerminateJobObject`.
- [ ] **Bidirectional schema bridge (OpenAPI/MCP <-> C++26 DTO):** import
  external `openapi.json` specs and MCP tool catalogs into typed C++26 DTOs
  (P2996 reflection) at build time via `FetchContent` — no code generators,
  no protoc/openapi-generator step; the same bridge emits `inputSchema` back
  for `tools/list` responses, keeping the reflective path authoritative.
