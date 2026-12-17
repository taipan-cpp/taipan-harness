# Дорожная карта `taipan-mcp` и `taipan-harness` (Этап 4)

- [x] **Волна 1 (`libs/taipan_mcp`):** Ядро MCP (JSON-RPC 2.0), рефлексивная генерация `inputSchema` из C++26 P2996 + P3394 и `StdioTransport` (10/10 тестов).
- [x] **Волна 2 (`libs/taipan_mcp`):** Современный транспорт `StreamableHttpTransport` и живой `examples/mcp_demo_server` (14/14 тестов).
- [x] **Волна 3 (`libs/taipan_mcp`):** MCP `Resources`, `Prompts`, строковое экранирование `CallToolResult` и эталонный `examples/realworld_mcp_server` (15/15 тестов).
- [x] **Волна 4.1 (`libs/harness_core`):** Мульти-провайдерный потоковый LLM-клиент (профили `worker` + `architect`, `base_url`, прокси `HTTP_PROXY`/`SOCKS5`) и потоковый SSE-парсер `tool_calls` с Fail-Fast проверкой JSON.
- [ ] **Волна 4.2 (`libs/harness_core`):** Ядро агентского цикла, встроенные инструменты (`read_file`, `write_file`, `multi_edit`, `run_command` с `killpg`), «Цифровая овчарка» (`Watchdog Engine`: детектор 3 повторов ошибки/диффа, откат к зелёному чекпоинту и авто-эскалация `Worker → Architect`) и `Wave Queue`.
- [ ] **Волна 4.3 (`taipan-harness` CLI/TUI + MCP Client):** Динамическое подключение внешних MCP-серверов (`stdio` и `Streamable HTTP`) из `taipan.json` и компактный консольный TUI.
- [ ] **Волна 4.4 (Нативный голосовой интерфейс):** Push-to-Talk ввод с прямой линковкой C++ `whisper.cpp` и опциональный голосовой отчёт `--tts`.
- [ ] **Волна 4.5 (`taipan-harness` CLI + `deploy/remote-dev/`):** Режим демона `--daemon` с `attach` поверх локального Unix-сокета (безголовый headless-цикл на удалённой машине), адаптивный компактный режим вывода `--compact` для экрана смартфона (терминальная ширина/N строк, свёртка reasoning_content и SSE-токенов) и шаблон развёртывания `deploy/remote-dev/` (`Tailscale` для соединения, `tmux` для持久 сессии, `mosh` для роуминг-ввода, автозасыпание ВМ по простою через idle-hook + systemctl suspend).
