# INTENTS.md — архитектурные инварианты `taipan-harness`

## 1. Изоляция слоя `libs/taipan_mcp` (главный инвариант Волны 1)

- Библиотека `libs/taipan_mcp` (`taipan::mcp`) на 100% автономна и не зависит
  **ни от одного заголовка `harness/`** (в репозитории нет другого внутреннего
  слоя — зависимость только от публичного C++26 SDK `taipan`, подключённого
  через `FetchContent`).
- Цель: слой выносится в отдельный репозиторий `taipan-cpp/taipan-mcp` одним
  `git subtree split --prefix=libs/taipan_mcp` без перетаскивания CMake-целей
  харнесса, примеров или заглушек под конкретный транспорт.

## 2. Границы ответственности `taipan::mcp` (Волна 1)

- `taipan/mcp/json_rpc.hpp` — модели JSON-RPC 2.0 + диспетчер стандартных методов
  MCP (`initialize`, `notifications/initialized`, `ping`, `tools/list`,
  `tools/call`). Транспорт-агностичен (не знает про `std::cin`/`std::cout`).
- `taipan/mcp/tool_registry.hpp` — Zero-Boilerplate регистрация инструментов:
  `registry.add_tool<ArgsStruct>(name, description, handler)` генерирует
  `inputSchema` из P2996-метаданных (`std::meta::nonstatic_data_members_of`) и
  аннотаций P3394 (`taipan::openapi::min_length/max_length/min_val/max_val`),
  парсит и валидирует `arguments` Fail-Fast через `taipan::codec::parse_into`
  и сериализует результат через `taipan::codec::to_json` в
  `CallToolResult.content [{type:"text", text:...}]`.
- `taipan/mcp/transport.hpp` — абстрактный построчный (NDJSON) транспорт.
- `taipan/mcp/stdio_transport.hpp` — `StdioTransport` поверх произвольных
  `std::istream`/`std::ostream` (обёртка для `std::cin`/`std::cout`), чтобы
  гонять полный цикл MCP-сессии в памяти через `std::stringstream`.

## 3. Зависимости

- `taipan` — через `FetchContent`: по умолчанию `FETCHCONTENT_SOURCE_DIR_TAIPAN`
  указывает на `../taipan` (мгновенная локальная сборка без интернета), фоллбэк
  `https://github.com/taipan-cpp/taipan.git` (main). Тесты/примеры `taipan`
  принудительно выключаются (`TAIPAN_BUILD_TESTS=OFF`, `TAIPAN_BUILD_EXAMPLES=OFF`).
- `taipan::mcp` линкует только `taipan::codec` (json_lex/event_stream/parse_into/
  to_json + P3394-аннотации + reflect_utils). `taipan::core`/`http1`/`http2`/
  `io::epoll` доступны потребителям верхнего уровня, но не нужны слою Волны 1.
- GoogleTest — через `FetchContent` (фоллбэк `FETCHCONTENT_SOURCE_DIR_GOOGLETEST`
  на каталог исходников, например `/usr/src/googletest`).

## 4. Сборка

- CMakePresets `default`: `g++-16`, `-std=c++26 -freflection -fsanitize=address,undefined`,
  `build/`, `ctest --test-dir build --output-on-failure --timeout 10`.
