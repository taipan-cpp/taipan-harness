# taipan-harness

[![CI](https://github.com/taipan-cpp/taipan-harness/actions/workflows/ci.yml/badge.svg)](https://github.com/taipan-cpp/taipan-harness/actions/workflows/ci.yml) ![C++26 (P2996 Reflection)](https://img.shields.io/badge/C%2B%2B26-P2996%20Reflection-blue) [![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)

**Язык / Language:** [English](README.md) | [Русский](README.ru.md)

Изолированный C++26 MCP-слой (`taipan::mcp`) поверх базового `taipan`
(подключается исключительно через `FetchContent` — `codec`, `core`, `http1`,
`http2`, `io::epoll`) плюс три автономных SDK-слоя и Cordis-подобное микроядро:
нативный AI-харнесс с нулевым холодным стартом, потоковой Fail-Fast валидацией
LLM `tool_calls` и двухконтурной моделью управления (`Worker` → `Architect`).

Одна аннотированная структура, без макросов — вся поверхность MCP-инструмента,
которую видит клиент (включая `inputSchema`), генерируется рефлексией P2996 в
момент регистрации; некорректные аргументы отвергаются реестром (JSON-RPC
`-32602`) ещё до того, как тело обработчика вообще запустится:

```cpp
#include "taipan/mcp/tool_registry.hpp"

using namespace taipan::mcp;

// Вся публичная поверхность инструмента: одна структура с аннотациями P3394.
// schema_of<echo_args> превращает аннотации в "minLength":1 / "maxLength":64.
struct echo_args {
    [[=taipan::openapi::min_length{1}, =taipan::openapi::max_length{64}]] std::string text;
};

[[nodiscard]] static auto make_registry() -> tool_registry
{
    tool_registry reg;
    reg.add_tool<echo_args>(
        "echo", "Echo one non-empty string (1..64 chars).",
        [](const echo_args& a) -> std::expected<std::string, std::string> {
            return std::string{"echo: "} + a.text;
        });
    return reg;
}

auto main(int /*argc*/, char* /*argv*/[]) -> int
{
    const tool_registry reg = make_registry();
    std::cout << reg.list_tools_json() << '\n';          // reflected inputSchema for tools/list
    const auto ok = reg.call_tool_json("echo", R"({"text":"hello"})");
    std::cout << "accepted -> " << (ok ? *ok : ok.error().message) << '\n';
    const auto bad = reg.call_tool_json("echo", R"({"text":""})");   // min_length{1} rejects ""
    std::cout << "rejected -> " << (bad ? *bad : bad.error().message) << '\n';  // -32602, handler never run
    return (ok && !bad) ? EXIT_SUCCESS : EXIT_FAILURE;
}
```

- **Язык / тулчейн:** C++26, `g++-16 -freflection` (P2996) + структурные
  аннотации P3394. Без макросов: `inputSchema` MCP-инструмента генерируется
  рефлексией из одной аннотированной структуры аргументов.
- **Изоляция (INTENTS.md §2):** `libs/taipan_mcp`, `libs/taipan_llm`,
  `libs/taipan_watchdog` не включают заголовки друг друга и `harness_core`;
  ядро `taipan` живёт в `build/_deps` через `FetchContent`, копирование
  исходников `../taipan` запрещено (готово для `git subtree split`).
- **Ресурсы (AGENTS.md §3):** никаких логов на диск, `posix_spawnp` + `setpgid`
  + `kill(-pgid)` для дочерних команд, тесты только через
  `ctest --timeout 10`, дампы памяти ASan отключены
  (`deploy/dev-env/setup_ubuntu26.yml` устанавливает
  `limits.d/99-taipan-no-coredump.conf`).

## Модульная архитектура

```
libs/taipan_mcp      taipan::mcp      JSON-RPC 2.0, генерация рефлексивного
                                       inputSchema (P2996+P3394), StdioTransport,
                                       StreamableHttpTransport, Resources/Prompts.
                                       Зависит только от taipan::codec.
libs/taipan_llm      taipan::llm      Мультипровайдерный потоковый LLM-клиент
                                       (профили worker/architect, base_url,
                                       HTTP_PROXY/CONNECT), SSE-парсер tool_calls
                                       с Fail-Fast JSON-проверкой. taipan::codec/core/io::epoll.
libs/taipan_watchdog taipan::watchdog «Цифровая овчарка»: лимит шагов, детектор
                                       StuckInLoop, kill(-pgid) для зависших команд.
                                       Только стандартная библиотека (+taipan::codec).
libs/harness_core    taipan::harness  Cordis-подобное микроядро (~150–200 строк):
                                       Context, EventBus, ServiceRegistry, IPlugin,
                                       BuiltinToolsPlugin, WatchdogPlugin,
                                       McpClientPlugin (stdio/Streamable HTTP,
                                       register_mcp_plugin — горячее подключение
                                       новых C++26 MCP-плагинов агентом в рантайме),
                                       AgentLoop (эскалация Worker→Architect),
                                       WaveQueue (чекпоинт перед волной, git commit
                                       при успехе, откат при сбое).
apps/taipan_harness                   CLI/TUI: --wave "<task>" (одна волна с
                                       авто-commit/rollback), stdin REPL,
                                       --verbose (превью аргументов tool_calls),
                                       --config taipan.json, --max-turns 32.
```

SDK-слои автономны по построению: `taipan_mcp` ничего не знает об LLM,
watchdog или микроядре; рефлексивный «ран» (генерация схемы из аннотированной
структуры) просыпается только в потребительских единицах трансляции —
`examples/*` и `apps/*` — где `taipan::codec` приносит `-freflection` через
`target_link_libraries` (паттерн из AGENTS.md §4, тот же, что в
`taipan::codec::parse_into`).

## 1. Настройка окружения (Ubuntu 26.04, Ansible)

Плейбук `deploy/dev-env/setup_ubuntu26.yml` компактен и идемпотентен: он
устанавливает `g++-16`, `cmake`, `ninja-build`, `git`, `libssl-dev`,
`libgtest-dev` и записывает
`/etc/security/limits.d/99-taipan-no-coredump.conf` (`* hard/soft core 0`,
защищая диск от гигабайтных дампов памяти ASan). Он ничего не запускает, не
открывает портов, не записывает ключей; повторный запуск — пустая операция.

```bash
# только локальный запуск, без ssh/пароля (become: true внутри плейбука)
ansible-playbook -i localhost, -c local deploy/dev-env/setup_ubuntu26.yml
```

Требования: Python 3 + Ansible на целевой машине, Ubuntu 26.04 (тулчейн
g++-16 с `-freflection` обязателен — рефлексия C++26, на которой построена
генерация схем, отсутствует в g++-15).

## 2. Сборка

```bash
cmake --preset default            # build/, g++-16, -std=c++26 -freflection -fsanitize=address,undefined
cmake --build build -j 4
```

Пресет `default` (CMakePresets.json) фиксирует тулчейн и флаги из AGENTS.md §3;
локальный `../taipan` берётся через `FETCHCONTENT_SOURCE_DIR_TAIPAN` (без сети),
googletest — из `/usr/src/googletest`.

## 3. Тесты

Только через ctest, с таймаутом — без перенаправления stdout в файлы:

```bash
ctest --test-dir build --output-on-failure --timeout 10
```

Ожидаемый результат: 100% (mcp_sdk, llm_client, watchdog, microkernel,
agent_loop, mcp_client_plugin).

## 4. Быстрый старт

Минимальный воспроизводимый пример публикации MCP-инструмента — одна
аннотированная структура, без макросов; некорректные аргументы отвергаются
реестром (JSON-RPC `-32602`) до запуска обработчика:

```bash
cmake --build build -j 4 --target quickstart_mcp
./build/examples/quickstart_mcp/quickstart_mcp
# [{"name":"echo",...,"inputSchema":{"type":"object","properties":{"text":{...,"minLength":1,"maxLength":64}},"required":["text"],"additionalProperties":false}}]
# accepted -> echo: hello
# rejected -> invalid params: ... (field=text) ...
```

Живые серверы (тот же API реестра, плюс TCP): `examples/mcp_demo_server`
(`--stdio` | `--http <port> [--http2]`) и `examples/realworld_mcp_server`.

## 5. CLI `taipan_harness` (и короткий псевдоним `tpn`)

Рекомендуемая публичная точка входа — установленный бинарник. `cmake --install`
создаёт короткий псевдоним `tpn` → `taipan_harness` в
`CMAKE_INSTALL_PREFIX/bin` (симлинк на этапе установки, вне дерева сборки и вне
git):

```bash
cmake --install build --prefix /usr/local        # создаёт /usr/local/bin/taipan_harness + /usr/local/bin/tpn
taipan_harness --max-turns 32 --wave "fix the failing test in libs/taipan_mcp"
tpn --max-turns 32 --wave "fix the failing test in libs/taipan_mcp"

# из дерева сборки (там псевдонима нет):
./build/apps/taipan_harness/taipan_harness --verbose --wave "..."
./build/apps/taipan_harness/taipan_harness --config taipan.json
./build/apps/taipan_harness/taipan_harness --repo /path/to/tree     # git working tree (default: cwd)
# без --wave — REPL: одна цель-волна на строку stdin, exit/quit для выхода
```

Параметры:

```
taipan_harness (Wave 4.3): --config <path> (default taipan.json)
  --wave "<task>"     single wave via WaveQueue (auto commit/rollback)
  --repo <dir>        git working tree (default: cwd)
  --max-turns <N>     per-wave AgentLoop budget (default: taipan.json max_turns / 32)
  --verbose           print tool-call argument previews and architect escalation hints
  no --wave           REPL: one wave goal per stdin line (exit/quit)
```

`--wave` прогоняет одну волну через `WaveQueue`: чекпоинт перед волной, шаги
инструментов + алерты watchdog в компактном TUI-выводе, `git commit` при успехе
и откат к чекпоинту при сбое (`--verbose` добавляет превью аргументов и подсказки
эскалации Architect). Дочерние процессы (git, MCP-серверы) порождаются безопасно
через `posix_spawnp` (без интерполяции оболочки), каждый в собственной сессии
через `setpgid`, а зависший дочерний процесс убивается
`kill(-pgid, SIGKILL)`; `dlopen` никогда не попадает в адресное пространство
харнесса (INTENTS.md §3).

## 6. taipan.json

`taipan.example.json` — рабочий шаблон; скопируйте его в `taipan.json` и
заполните свои эндпоинты (никогда не храните настоящие ключи в репозитории —
только имена переменных окружения в `api_key_env`). Пара по умолчанию — локальный
профиль `worker` плюс бесплатный **Gemini Architect** (Google AI Studio) —
`gemini-2.5-flash` через OpenAI-совместимый эндпоинт
`https://generativelanguage.googleapis.com/v1beta/openai/chat/completions`,
ключ берётся из переменной окружения `GEMINI_API_KEY`:

```json
{
  "worker":    {"name": "worker",    "base_url": "http://127.0.0.1:8080/v1/chat/completions", "api_key_env": "TAIPAN_WORKER_TOKEN",    "model": "taipan-worker",    "proxy_url": "", "timeout_ms": 30000, "temperature": 0.3, "max_tokens": 4096, "min_request_interval_ms": 2500, "stream": false},
  "architect": {"name": "architect", "base_url": "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions", "api_key_env": "GEMINI_API_KEY", "model": "gemini-2.5-flash", "proxy_url": "", "timeout_ms": 60000, "temperature": 0.7, "max_tokens": 8192, "min_request_interval_ms": 2500, "stream": false},
  "proxy_url": "",
  "max_turns": 32,
  "mcp_servers": [
    {"name": "realworld_mcp_server", "transport": "stdio", "command": "./examples/realworld_mcp_server/realworld_mcp_server", "args": ["--stdio"], "url": "", "timeout_ms": 30000}
  ]
}
```

`min_request_interval_ms: 2500` — троттлинг на стороне клиента (защита от
25 RPM / HTTP 429); в шаблоне `stream: false`, SSE-потоковая передача включается
тем же флагом на провайдере. `max_turns: 32` — встроенный бюджет AgentLoop на
одну волну, переопределяемый в CLI через `--max-turns 32`.

## 7. Границы (что НЕ трогать)

- `../taipan` — соседний репозиторий, только для чтения через FetchContent.
- `taipan_llm` / `harness_core` — логика волн 4.1–4.3 в этой публикации не
  меняется; новые примеры живут в `examples/` (потребительский слой).
- Диагностические логи — только stdout, никогда `/tmp/*.log` и никогда файлы
  внутри репозитория (AGENTS.md §3).
