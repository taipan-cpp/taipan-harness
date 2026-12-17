# Архитектурные намерения и инварианты (`taipan-harness`)

## 1. Главная цель (Core Intent)
Создать нативный C++26 AI-харнесс (`taipan-harness`) с нулевым временем холодного старта, потоковой Fail-Fast валидацией `tool_calls` от LLM, двухконтурной моделью управления (`Worker` + `Architect`), встроенной защитой от зацикливания («Цифровая овчарка» `Watchdog Engine`) и нативным голосовым интерфейсом (`whisper.cpp`).

## 2. Ограниченные контексты (Bounded Contexts) и правила зависимостей
1. **`libs/taipan_mcp` (`taipan::mcp`) — Автономный MCP SDK:**
   - Реализует протокол MCP (`JSON-RPC 2.0`, `Tools`, `Resources`, `Prompts`, `StdioTransport`, `StreamableHttpTransport`) с автогенерацией JSON Schema из C++26 P2996 + P3394.
   - **Жёсткий инвариант:** Запрещено включать любые заголовки из `libs/harness_core` или `harness/` (библиотека выделяется через `git subtree split` в самостоятельный Open Source репозиторий `taipan-cpp/taipan-mcp`).
2. **`libs/harness_core` (`taipan::harness`) — Ядро AI-агента:**
   - Реализует мульти-провайдерный потоковый LLM-клиент (`/v1/chat/completions`, SSE), потоковый парсер `tool_calls`, встроенные безопасные инструменты, «Цифровую овчарку» (`Watchdog Engine`) и транзакционную очередь волн (`Wave Queue`).
   - **Инвариант:** Зависит от `taipan` (`codec`, `core`, `io::epoll`, `http1`, `http2`) и `taipan::mcp`. Никаких гигабайтных логов на диск и блокирующих вызовов без таймаута.
3. **`examples/*` и CLI/Voice слой:**
   - Тонкая точка входа: компактный терминальный интерфейс (TUI), Push-to-Talk ввод через нативный C++ `whisper.cpp` и опциональная озвучка `--tts`.
