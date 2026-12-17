# Архитектура `taipan-harness` (Strategic & Tactical DDD)

## 1. Стратегическое проектирование (Domain Classification)

Экосистема строится на базе zero-dependency ядра `taipan` и разделена на три уровня доменов по принципам **DDD (Ports & Adapters)** и **Intent-Driven Development**:

| Тип домена | Модули | Зона ответственности и ключевая ценность |
| :--- | :--- | :--- |
| **Core Domain** *(Ключевое преимущество)* | `taipan::codec`<br>`taipan::mcp`<br>`taipan::harness` | • Потоковый парсинг и валидация C++26 (`P2996` + `P3394`) без DOM.<br>• Первый C++26 MCP SDK (`Tools`, `Resources`, `Prompts`) с автосхемами.<br>• Cordis-like микроядро (`Context`, `EventBus`, `IPlugin`) и оркестрация `WaveQueue`. |
| **Supporting Domain** *(Поддерживающие)* | `taipan::web`<br>`taipan::llm`<br>`taipan::watchdog`<br>`taipan::voice` | • Роутинг, OpenAPI и *Fail-Fast* отсечка (`AbortSignal`).<br>• Мульти-провайдерный SSE-клиент LLM с потоковой проверкой `tool_calls`.<br>• «Цифровая овчарка» (`WatchdogEngine`): детектор зацикливания и git-чекпоинты.<br>• Нативный голосовой ввод (`whisper.cpp`) и опциональный `--tts`. |
| **Generic Subdomain** *(Инфраструктура)* | `taipan::io::epoll`<br>`taipan::http1` / `http2`<br>`taipan::sandbox` | • Асинхронный цикл событий Linux (`epoll`) за стерильным портом `IoEngine`.<br>• Транспорты HTTP/1.1 и бинарный HTTP/2 (`http2_raw` + HPACK).<br>• Изолированный запуск процессов (`setpgid` / `killpg`) и кольцевые буферы. |

---

## 2. Карта Контекстов (Context Map)

```text
  [ Generic Subdomains ]            [ Core & Supporting ]              [ Agent Orchestration ]
┌─────────────────────────┐       ┌───────────────────────┐        ┌───────────────────────────┐
│   taipan::io::epoll     │       │     taipan::codec     │        │     taipan::harness       │
│  taipan::http1 / http2  │──────▶│      taipan::web      │───────▶│  (Cordis Microkernel +    │
│ (Adapters for IoEngine) │  OHS  │   (Ports & Router)    │  SDK   │   AgentLoop + WaveQueue)  │
└─────────────────────────┘       └───────────────────────┘        └──────┬──────┬──────┬──────┘
                                              │                           │      │      │
                                              ▼ OHS / PL             ACL  │      │      │
                                  ┌───────────────────────┐               │      │      │
                                  │     taipan::mcp       │◀──────────────┘      │      │
                                  │  (Tools / Res / Prm)  │                      │      │
                                  └───────────────────────┘                      │      │
                                                                         OHS/PL  │      │
                                  ┌───────────────────────┐                      │      │
                                  │     taipan::llm       │◀─────────────────────┘      │
                                  │ (SSE + tool_calls)    │                             │
                                  └───────────────────────┘                             │
                                                                                OHS/PL  │
                                  ┌───────────────────────┐                             │
                                  │   taipan::watchdog    │◀────────────────────────────┘
                                  │ (Loop & Diff Guard)   │
                                  └───────────────────────┘
```

### Паттерны связей на карте
* **Published Language (PL):** C++26 структуры данных с аннотациями `P3394`, а также JSON-RPC 2.0 схемы MCP и OpenAI Chat Completions.
* **Open Host Service (OHS):** `taipan::mcp`, `taipan::llm` и `taipan::watchdog` предоставляют чистые публичные контракты CMake (`ALIAS taipan::*`) и могут выделяться в независимые репозитории через `git subtree split`.
* **Anti-Corruption Layer (ACL):**
  1. Потоковый лексер `taipan::codec` отсекает невалидный JSON и битые `tool_calls` от LLM на лету до попадания в бизнес-логику.
  2. Слой `BuiltinToolsPlugin` изолирует ядро агента от нестабильных дочерних процессов ОС (`killpg`, лимит вывода в памяти).
* **Separate Ways:** `taipan::mcp`, `taipan::llm` и `taipan::watchdog` **не знают друг о друге** — их связывает только оркестратор `taipan::harness` через шину событий `EventBus`.

---

## 3. Единый язык (Ubiquitous Language)

* **Контракт (Contract / DTO):** C++26 структура с аннотациями `P3394`, одновременно задающая правила валидации, OpenAPI и MCP `inputSchema`.
* **Fail-Fast отсечка:** Мгновенное прерывание потока при обнаружении первого невалидного токена или несбалансированного JSON аргументов.
* **Контекст и Плагин (`Context` & `IPlugin`):** Cordis-like единица расширения харнесса с иерархическим жизненным циклом (`fork()` / `dispose()`), сервисами (`provide` / `inject`) и типизированной шиной событий (`EventBus`).
* **Цифровая овчарка (`WatchdogEngine`):** Автономный сторожевой модуль, отслеживающий зацикливание по хешу ошибок и `git diff`, управляющий git-чекпоинтами и инициирующий эскалацию `Worker -> Architect`.
* **Волна (`Wave`):** Атомарная транзакционная задача в `WaveQueue`, завершающаяся зелёным прогоном `ctest` под санитайзерами и `git commit`.

## 4. Саморасширение харнесса (Self-Extending Plugin Architecture)
Харнесс поддерживает создание и исполнение новых плагинов агентом в рантайме без риска падения ядра:
* **Горячее подключение (Hot-Reload MCP Plugins):** Агент генерирует автономный C++26 бинарник на базе `taipan::mcp`, компилирует его, проверяет тестами и регистрирует в `Context` через `register_mcp_plugin` (`stdio` / `Streamable HTTP`) без перезапуска харнесса.
* **Транзакционная самомодификация (Self-Rebuild with Rollback):** При добавлении встроенного Cordis-плагина (`IPlugin`) пересборка и прогон `ctest` проходят под защитой `WatchdogEngine` с откатом к чекпоинту при любом сбое.
