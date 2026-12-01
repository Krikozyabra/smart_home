# План реализации модуля nlu

Статус — первая итерация и исправления по итогам ревью реализованы. Замеры с обученными моделями на целевой плате выполняются отдельно.
Основание: [spec.md](spec.md), [design.md](design.md), `AGENTS.md`.
Целевая платформа — Linux, Raspberry Pi 4b 8/120 (SD-card), CMake 3.20+, публичный API C++17.

---

## 1. Соответствие требованиям спецификации (первая итерация)

| Требование | Реализация | Способ проверки |
|---|---|---|
| **NLU-001** | `NluConfig` (`fast_intents_path`, `context_tokens >= 512`, запас `>= 384`) и `validateConfig()` | Юнит-тесты путей, потоков `1..4`, порогов, размеров контекста |
| **NLU-002** | `HomeContextSnapshot` (`topology_revision`, `state_revision`), `PendingClarification` | Тесты независимого снимка и раздельной инвалидации ревизий |
| **NLU-003** | `RussianTextNorm`, разрешение `PendingClarification`, `Stage1FastRouter` (ONNX, `allow_spinning=0`) + `Stage2LlamaFallback` (`llama.cpp` + GBNF + KV-кэш) | Тесты маршрутизации по порогу/отрыву, удержания KV-кэша при смене только `state_revision` |
| **NLU-004** | Набор `NluAction` первой итерации (устройства, группы, чтение, `scan`/`save`, `AddOrUpdateRoom`, `AssignDeviceRoom`, `AddDeviceRequest` без ID, `Clarify`/`Reject`) | Тесты разбора и валидации каждого варианта действия |
| **NLU-005** | `AmbiguityPolicy` (`Clarify` по умолчанию, `ApplyToGroup`, `Reject`) и безопасное переключение в одном потоке | Тесты переключения политики и поведения при неоднозначной цели |
| **NLU-006** | `ActionValidator` по `HomeContextSnapshot` и `CapabilityCatalog`, запрет сырого Cypher | Негативные тесты с несуществующими ID, пустой группой, неверной связкой `ability_id`/`operation_id` и значениями вне границ |
| **NLU-007** | `NluResult` без финального `spoken_reply` (ответ перенесён в `runtime`), `Reject` на пустом вводе, `invalid_argument` на битом UTF-8 | Тесты пустых/пробельных строк и некорректных UTF-8 байтов |
| **NLU-008** | C++17 заголовки, PIMPL, прогрев в конструкторе, последовательный инференс | Тест отдельного C++17-потребителя, move-состояния и повторных вызовов |
| **NLU-009** | `invalid_argument` / `runtime_error`, диагностика через `SmartHome::Logging` | Негативные тесты сбоев моделей и инференса |

---

## 2. Последовательность работ (Work Breakdown Structure)

### Шаг 1: Инфраструктура сборки и SDK
- [x] 1.1. Добавлен `cmake/LlamaCpp.cmake` с `SMART_HOME_LLAMA_DIR`, опциональным `FetchContent`, отключёнными GPU-бэкендами и настройками для Cortex-A72.
- [x] 1.2. Создан каталог `nlu/` (`include/nlu/`, `src/`, `CMakeLists.txt`).
- [x] 1.3. Настроен таргет `smart_home_nlu` (`SmartHome::Nlu`) под флагом `SMART_HOME_BUILD_NLU` с публичным C++17 и приватными SDK.
- [x] 1.4. Подключены `nlu` в корневой `CMakeLists.txt` и входы документации в `cmake/Docs.cmake`.

### Шаг 2: Публичные контракты C++17
- [x] 2.1. Добавлены `NluConfig`, `AmbiguityPolicy` и `validateConfig()`.
- [x] 2.2. Добавлены снимок с раздельными ревизиями, уточнения, действия и результаты.
- [x] 2.3. Добавлены `INluEngine` и `CascadeNluEngine` с русской Doxygen-документацией.

### Шаг 3: Внутренняя реализация Way 6A
- [x] 3.1. Реализованы проверка UTF-8, нормализация, числительные, цвета и нечёткое сопоставление.
- [x] 3.2. Реализованы WordPiece, ONNX-сессия с `allow_spinning=0`, ранжирование намерений и извлечение параметров.
- [x] 3.3. Реализована GBNF по снимку топологии.
- [x] 3.4. Реализованы вывод с GBNF и повторное использование KV-префикса по `topology_revision`.
- [x] 3.5. Реализованы каскад, детерминированная проверка, политики неоднозначности и приватные точки тестирования.

### Шаг 4: Тестирование и документация
- [x] 4.1. `tests/NluTests.cpp` проверяет каскад, раздельные ревизии, GBNF, валидацию действий, политики и уточнения без обученных весов и сети.
- [x] 4.2. `tests/NluModelTests.cpp` измеряет долю обращений на каждую ступень, точность, задержку и пиковый RSS.
- [x] 4.3. Цели зарегистрированы в `tests/CMakeLists.txt`. `nlu_model_tests` регистрируется в CTest при заданных путях к моделям и данным.

### Шаг 5: Исправления по итогам ревью кода
- [x] 5.1. `RussianTextNorm`: обработка незакрытой кавычки как разделителя в `parseRussianText()` и поддержка творительного падежа цветов (`-ым`/`-им`) в `spokenColor()`.
- [x] 5.2. `FastActions`: игнорирование цитируемых слов при поиске `roomNoun` в `roomEdit()` (`!word.quoted`) и добавление `"цветом"` в `descriptiveWord()`.
- [x] 5.3. `Clarification` и `ActionValidator`: сохранение ведущих предлогов (`в`/`во`/`на`) в свободных ответах `Kind::OperationValue` для `AddOrUpdateRoom`/`AddDeviceRequest`, явный отказ при отсутствии комнат в `AssignDeviceRoom` и запрет непустых `arguments` в `validPending()` при `Kind::OperationValue` и `Purpose::Operation`.
- [x] 5.4. `Stage2LlamaFallback`: маршрутизация логов `llama.cpp` через `llama_log_set` в `SmartHome::Logging` (уровни предупреждений и ошибок, подавление информационного/отладочного шума).
- [x] 5.5. `NluTests`: регрессионные тесты на незакрытые кавычки, творительный падеж цветов, цитируемые имена комнат со словом «комната», имена с ведущим предлогом при уточнении, многошаговое уточнение `TargetDevice -> OperationValue`, неоднозначность `ReadStatus`, пустой список комнат при `AssignDeviceRoom` и отклонение `Kind::OperationValue` с непустыми `arguments`.

### Вторая итерация (вне текущего объёма)
- Расширение `NluAction` операциями удаления/переименования устройств и удаления/отвязки комнат после реализации `ST-010`/`ST-011`, `DM-007`/`DM-008`, `DeviceRegistry::remove()` и ослабления `validateGraph()` в `src/main.cpp`.

---

## 3. План верификации

```sh
cmake -B build -S . -DSMART_HOME_BUILD_NLU=ON -DSMART_HOME_LLAMA_DIR=/path/to/llama-sdk
cmake --build build -j 4
ctest --test-dir build --output-on-failure
cmake --build build --target docs
clang-format --dry-run --Werror nlu/include/nlu/*.h nlu/src/*.h nlu/src/*.cpp tests/NluTests.cpp tests/NluModelTests.cpp
git diff --check
```

После шага 5 на Linux x86-64 `cmake --build` и `ctest --output-on-failure` прошли с
включёнными NLU и TTS и установленным SDK llama.cpp b6500, 38 из 38 тестов.
`ctest -R '^nlu_tests$'` прошёл с ASan/UBSan и в отдельной сборке через
`FetchContent` из локальной копии закреплённых исходников. Прямой запуск с
синтетическими ONNX и GGUF проверил обе ступени через `CascadeNluEngine`
при обновлении свойств и топологии. При пороге `Trace` проверены передача
предупреждений и ошибок `llama.cpp` и фильтрация информационных и отладочных
сообщений SDK. `clang-format --dry-run --Werror` и
`git diff --check` прошли. Цель `docs` собралась с предупреждением о ссылке
на спецификацию `voice` из документации `runtime`.

Точность, задержка и пиковый RSS с обученными моделями и на Raspberry Pi 4b
остаются для отдельного запуска `nlu_model_tests`.
