# Дорожная карта `taipan-mcp`, `taipan-llm`, `taipan-watchdog` и `taipan-harness` (Этап 4)

- [x] **Волна 1 (`libs/taipan_mcp`):** Ядро MCP (JSON-RPC 2.0), рефлексивная генерация `inputSchema` из C++26 P2996 + P3394 и `StdioTransport` (10/10 тестов).
- [x] **Волна 2 (`libs/taipan_mcp`):** Современный транспорт `StreamableHttpTransport` и живой `examples/mcp_demo_server` (14/14 тестов).
- [x] **Волна 3 (`libs/taipan_mcp`):** MCP `Resources`, `Prompts`, строковое экранирование `CallToolResult` и эталонный `examples/realworld_mcp_server` (15/15 тестов).
- [x] **Волна 4.1 (`libs/taipan_llm`):** Мульти-провайдерный потоковый LLM-клиент (профили `worker` + `architect`, `base_url`, прокси `HTTP_PROXY`/`CONNECT`) и потоковый SSE-парсер `tool_calls` с Fail-Fast проверкой JSON (24/24 тестов).
- [x] **Волна 4.2 (Изоляция SDK + Cordis-like микроядро + «Цифровая овчарка»):**
  - Вынос LLM-клиента в `libs/taipan_llm` (`taipan::llm`) и реализация автономного `libs/taipan_watchdog` (`taipan::watchdog`).
  - Реализация в `libs/harness_core` лёгкого Cordis-like микроядра (`Context`, `EventBus`, `ServiceRegistry`, `IPlugin`), `BuiltinToolsPlugin`, `WatchdogPlugin`, `AgentLoop` (с двухконтурной эскалацией `Worker -> Architect`) и `WaveQueue` (чекпоинт перед волной, `git commit` при успехе, откат при провале).
- [ ] **Волна 4.3 (`taipan-harness` CLI/TUI + Саморасширяемый MCP Client Plugin):** Динамическое подключение MCP-серверов (`stdio` и `Streamable HTTP`), инструмент `register_mcp_plugin` для генерации, компиляции и горячего подключения новых C++26 MCP-плагинов агентом на лету, плюс клиентский троттлинг `min_request_interval_ms` (защита от 25 RPM / HTTP 429) и компактный терминальный TUI.
- [ ] **Волна 4.4 (Нативный голосовой интерфейс):** Плагин `VoicePlugin` с Push-to-Talk вводом через нативный C++ `whisper.cpp` и опциональным голосовым отчётом `--tts`.
- [ ] **Волна 4.5 (Mobile & Remote Headless Mode):** Режим демона `--daemon` + `attach` поверх локального Unix-сокета, адаптивный компактный вывод `--compact` для смартфона и шаблон `deploy/remote-dev/` (`Tailscale` + `tmux` + `mosh` + автозасыпание ВМ).
