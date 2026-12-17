# Архитектурные намерения и инварианты (`taipan-harness`)

## 1. Главная цель (Core Intent)
Создать модульный, нативный C++26 AI-харнесс (`taipan-harness`) с нулевым временем холодного старта, потоковой Fail-Fast валидацией `tool_calls` от LLM, двухконтурной моделью управления (`Worker` + `Architect`), автономным сторожем (`taipan::watchdog`), удалённым мобильным режимом (`--daemon`) и нативным голосовым вводом (`whisper.cpp`).

## 2. Жёсткие правила изоляции слоёв (Bounded Contexts)
1. **`libs/taipan_mcp` (`taipan::mcp`) — Автономный MCP SDK:**
   - Запрещено включать заголовки из `taipan_llm`, `taipan_watchdog` или `harness_core`.
2. **`libs/taipan_llm` (`taipan::llm`) — Автономный потоковый LLM-клиент:**
   - Зависит только от базового `taipan` (`codec`, `core`, `io::epoll`). Запрещено включать заголовки из `taipan_mcp`, `taipan_watchdog` или `harness_core`.
3. **`libs/taipan_watchdog` (`taipan::watchdog`) — Автономная «Цифровая овчарка»:**
   - Зависит только от стандартной библиотеки C++26 (и опционально `taipan::codec`). Запрещено включать заголовки из `harness_core`, `taipan_llm` или `taipan_mcp`.
4. **`libs/harness_core` (`taipan::harness`) — Cordis-like микроядро и оркестратор:**
   - Объединяет `taipan::llm`, `taipan::mcp` и `taipan::watchdog` через лёгкий `Context`, `EventBus` и плагины (`IPlugin`).
   - **Инвариант простоты:** Микроядро (`Context` + `EventBus` + `ServiceRegistry` + `IPlugin`) должно оставаться компактным (~150–200 строк без тяжёлых variadic-шаблонов), чтобы `g++-16 -freflection` компилировал его мгновенно.
   - **Инвариант безопасности:** Никаких гигабайтных логов на диск, обязательный `setpgid` + `kill(-pgid, SIGKILL)` для дочерних команд и обязательный `--timeout 10` при запуске тестов.

## 3. Инвариант безопасного саморасширения
- Запрещено использовать динамическую загрузку `.so` через `dlopen` в адресное пространство ядра харнесса (защита от ABI-конфликтов и падений по `SIGSEGV`).
- Новые пользовательские плагины, создаваемые агентом на лету, запускаются как изолированные процессы `taipan::mcp` (`stdio` или `Streamable HTTP`) и подключаются через `McpClientPlugin`.
