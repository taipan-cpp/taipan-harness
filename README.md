# taipan-harness

Изолированный C++26 MCP-слой (`taipan::mcp`) поверх базового `taipan`
(подключается только через `FetchContent` — `codec`, `core`, `http1`, `http2`,
`io::epoll`) плюс три автономных SDK-слоя и Cordis-like микроядро: нативный
AI-харнесс с нулевым холодным стартом, потоковой Fail-Fast валидацией
`tool_calls` от LLM и двухконтурным управлением (`Worker` → `Architect`).

- **Язык/тулчейн:** C++26, `g++-16 -freflection` (P2996) + P3394 структурные
  аннотации. Никаких макросов: `inputSchema` MCP-инструмента генерируется
  рефлексией из одной аннотированной структуры аргументов.
- **Изоляция (INTENTS.md §2):** `libs/taipan_mcp`, `libs/taipan_llm`,
  `libs/taipan_watchdog` не включают заголовки друг друга и `harness_core`;
  ядро `taipan` живёт в `build/_deps` через `FetchContent`, копирование
  исходников `../taipan` запрещено (готово к `git subtree split`).
- **Ресурсы (AGENTS.md §3):** никаких логов на диск, `setpgid` + `kill(-pgid)`
  для дочерних команд, тесты только через `ctest --timeout 10`, core-дампы
  ASan выключены (`deploy/dev-env/setup_ubuntu26.yml` ставит
  `limits.d/99-taipan-no-coredump.conf`).

## Архитектура модулей

```
libs/taipan_mcp      taipan::mcp      JSON-RPC 2.0, рефлексивная генерация
                                      inputSchema (P2996+P3394), StdioTransport,
                                      StreamableHttpTransport, Resources/Prompts.
                                      Зависит только от taipan::codec.
libs/taipan_llm      taipan::llm      Мульти-провайдерный потоковый LLM-клиент
                                      (профили worker/architect, base_url,
                                      HTTP_PROXY/CONNECT), SSE-парсер tool_calls
                                      с Fail-Fast проверкой JSON. taipan::codec/core/io::epoll.
libs/taipan_watchdog taipan::watchdog «Цифровая овчарка»: лимит шагов, детектор
                                      StuckInLoop, kill(-pgid) зависших команд.
                                      Только стандартная библиотека (+taipan::codec).
libs/harness_core    taipan::harness  Cordis-like микроядро (~150–200 строк):
                                      Context, EventBus, ServiceRegistry, IPlugin,
                                      BuiltinToolsPlugin, WatchdogPlugin,
                                      McpClientPlugin (stdio/Streamable HTTP,
                                      register_mcp_plugin — горячее подключение
                                      новых C++26 MCP-плагинов агентом на лету),
                                      AgentLoop (эскалация Worker→Architect),
                                      WaveQueue (чекпоинт перед волной, git commit
                                      при успехе, откат при провале).
apps/taipan_harness                   CLI/TUI: --wave "<задача>" (одна волна с
                                      авто commit/rollback), REPL построчно,
                                      --verbose (превью аргументов tool_calls),
                                      --config taipan.json.
```

Слои SDK автономны по построению: `taipan_mcp` не знает ни про LLM, ни про
watchdog, ни про микроядро; рефлексивные «ступеньки» (генерация схемы из
аннотированной структуры) оживают только в consumer-TU — `examples/*` и
`apps/*` — куда `taipan::codec` приносит `-freflection` через
`target_link_libraries` (паттерн AGENTS.md §4, тот же, что в
`taipan::codec::parse_into`).

## 1. Развёртывание среды (Ubuntu 26.04, Ansible)

Плейбук `deploy/dev-env/setup_ubuntu26.yml` — компактный и идемпотентный:
ставит `g++-16`, `cmake`, `ninja-build`, `git`, `libssl-dev`, `libgtest-dev`
и пишет `/etc/security/limits.d/99-taipan-no-coredump.conf` (`* hard/soft core 0`,
защита диска от гигабайтных core-дампов ASan). Ничего не запускает, портов не
открывает, ключей не пишет; повторный запуск — no-op.

```bash
# только локально, без ssh/password (become: true внутри плейбука)
ansible-playbook -i localhost, -c local deploy/dev-env/setup_ubuntu26.yml
```

Требования: Python 3 + Ansible на целевой машине, Ubuntu 26.04 (тулчейн
g++-16 с `-freflection` обязателен — C++26-рефлексия, на которой построена
генерация схем, в g++-15 отсутствует).

## 2. Сборка

```bash
cmake --preset default            # build/, g++-16, -std=c++26 -freflection -fsanitize=address,undefined
cmake --build build -j 4
```

Preset `default` (CMakePresets.json) фиксирует тулчейн и флаги из AGENTS.md §3;
локальный `../taipan` берётся через `FETCHCONTENT_SOURCE_DIR_TAIPAN` (без сети),
googletest — из `/usr/src/googletest`.

## 3. Тесты

Только через ctest, с таймаутом — без перенаправления вывода в файлы:

```bash
ctest --test-dir build --output-on-failure --timeout 10
```

Ожидаемый результат: 100% (mcp_sdk, llm_client, watchdog, microkernel,
agent_loop, mcp_client_plugin).

## 4. Быстрый старт

Минимальный воспроизводимый пример публикации MCP-инструмента — одна
структура с аннотациями, без макросов; невалидные аргументы отклоняются
реестром (JSON-RPC `-32602`) до вызова обработчика:

```bash
cmake --build build -j 4 --target quickstart_mcp
./build/examples/quickstart_mcp/quickstart_mcp
# [{"name":"echo",...,"inputSchema":{"type":"object","properties":{"text":{...,"minLength":1,"maxLength":64}},"required":["text"],"additionalProperties":false}}]
# accepted -> echo: hello
# rejected -> invalid params: ... (field=text) ...
```

Живые серверы (тот же registry API, плюс TCP): `examples/mcp_demo_server`
(`--stdio` | `--http <port> [--http2]`) и `examples/realworld_mcp_server`.

## 5. taipan_harness CLI

```bash
./build/apps/taipan_harness/taipan_harness --wave "исправь failing-тест в libs/taipan_mcp"
# [step] workspace_echo ok
# [watchdog] ...
# [commit] <git diff первой строки>     (или [rollback] при провале волны)

./build/apps/taipan_harness/taipan_harness --verbose --wave "..."   # превью аргументов tool_calls (первые 120 симв.)
./build/apps/taipan_harness/taipan_harness --config taipan.json     # свой путь к конфигу (по умолчанию ./taipan.json)
./build/apps/taipan_harness/taipan_harness --repo /path/to/tree     # рабочая git-директория (по умолчанию cwd)
# без --wave — REPL: одна цель волны на строку stdin, exit/quit для выхода
```

`--wave` гоняет одну волну через `WaveQueue`: чекпоинт перед волной, шаги
инструментов + алерты сторожа в компактном TUI-выводе, `git commit` при
успехе и откат к чекпоинту при провале (`--verbose` добавляет превью
аргументов и подсказки эскалации Architect). Дочерние MCP-серверы
поднимаются как изолированные процессы (`stdio` или Streamable HTTP) —
никакого `dlopen` в адресное пространство ядра (INTENTS.md §3).

## 6. taipan.json

`taipan.example.json` — рабочий шаблон; скопируйте в `taipan.json` и
подставьте свои endpoints (реальные ключи не хранить в репозитории — только
имена переменных окружения в `api_key_env`):

```json
{
  "worker":    {"name": "worker",    "base_url": "http://127.0.0.1:8080/v1/chat/completions", "api_key_env": "TAIPAN_WORKER_TOKEN",    "model": "taipan-worker",    "proxy_url": "", "timeout_ms": 30000, "temperature": 0.3, "max_tokens": 4096, "min_request_interval_ms": 2500, "stream": false},
  "architect": {"name": "architect", "base_url": "http://127.0.0.1:8081/v1/chat/completions", "api_key_env": "TAIPAN_ARCHITECT_TOKEN", "model": "taipan-architect", "proxy_url": "", "timeout_ms": 60000, "temperature": 0.7, "max_tokens": 8192, "min_request_interval_ms": 2500, "stream": false},
  "proxy_url": "",
  "mcp_servers": [
    {"name": "quickstart_mcp", "transport": "stdio", "command": "./build/examples/quickstart_mcp/quickstart_mcp", "args": [], "url": "", "timeout_ms": 30000}
  ]
}
```

`min_request_interval_ms: 2500` — клиентский троттлинг (защита от 25 RPM /
HTTP 429); `stream: false` в шаблоне, SSE-поток включается тем же флагом у
провайдера.

## 7. Границы (что НЕ трогать)

- `../taipan` — соседний репозиторий, только чтение через FetchContent.
- `taipan_llm` / `harness_core` — логика волн 4.1–4.3 не меняется в этой
  публикации; новые примеры живут в `examples/` (consumer-слой).
- Диагностические логи — только в stdout, никогда в `/tmp/*.log` и никогда
  файлами в репозитории (AGENTS.md §3).
