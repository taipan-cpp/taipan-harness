# ROADMAP.md — волны разработки `taipan-harness`

## Волна 0 — каркас монорепозитория (выполнено)
- `CMakeLists.txt` + `CMakePresets.json` (`default`: `g++-16`,
  `-std=c++26 -freflection -fsanitize=address,undefined`), `.gitignore`,
  `AGENTS.md`, `INTENTS.md`, `ROADMAP.md`.
- `taipan` через `FetchContent` (`FETCHCONTENT_SOURCE_DIR_TAIPAN` → `../taipan`
  для мгновенной локальной сборки, фоллбэк GitHub). GoogleTest через
  `FetchContent`. Целевые таргеты `taipan::codec/core/http1/http2/io::epoll`
  подключаются без конфликтов, тесты/примеры `taipan` выключены.

## Волна 1 — ядро C++26 MCP SDK (этот коммит)
- `libs/taipan_mcp` (`taipan::mcp`, ALIAS-таргет `taipan_mcp`).
- `taipan/mcp/json_rpc.hpp` — JSON-RPC 2.0 модели и диспетчер стандартных
  методов MCP (`initialize`, `notifications/initialized`, `ping`, `tools/list`,
  `tools/call`); NDJSON-фрейминг не знает про транспорт.
- `taipan/mcp/tool_registry.hpp` — `registry.add_tool<ArgsStruct>(...)`:
  `inputSchema` генерируется из P2996 (`std::meta::nonstatic_data_members_of`)
  + P3394 (`taipan::openapi::*`), Fail-Fast парсинг `arguments` через
  `taipan::codec::parse_into<ArgsStruct>`, результат сериализуется
  `taipan::codec::to_json` в `CallToolResult.content [{type:"text", text:...}]`.
- `taipan/mcp/transport.hpp` — абстрактный NDJSON-транспорт.
- `taipan/mcp/stdio_transport.hpp` — `StdioTransport` поверх `std::istream` /
  `std::ostream` (обёртка для `std::cin`/`std::cout`); полный цикл сессии
  в памяти через `std::stringstream`.
- Тесты `libs/taipan_mcp/tests/test_mcp_sdk.cpp`: автогенерация `inputSchema`,
  полный цикл `initialize` → `tools/list` → `tools/call` (успех + Fail-Fast
  `-32602` на невалидных аргументах + неизвестный инструмент `-32601`).
- Коммит: `feat(mcp): initialize taipan-harness and implement C++26 MCP SDK core with P2996 tool schemas`.

## Волна 2 — инструменты-сэмплы + история диалога (планируемо)
- Базовый набор инструментов (echo, add, greet), `tools/call` на реальном
  LLM-транспорте, контекст диалога `ConversationStore`.

## Волна 3 — ресурсы/промпты + HTTP-транспорт (планируемо)
- MCP `resources/list`, `prompts/list`, `stdio`-мост в `taipan::http1` /
  `taipan::http2` SSE-эндпоинт.

## Волна 4 — LSP-профиль и CI (планируемо)
- JSON-RPC 2.0 LSP-слой над тем же `tool_registry`, `git subtree split
  --prefix=libs/taipan_mcp` в `taipan-cpp/taipan-mcp`, CI-пресеты.
